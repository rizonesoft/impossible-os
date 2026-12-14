/* ============================================================================
 * nt_syscall.c -- NT native syscall wrappers (SSDT migration layer)
 *
 * Wraps the existing SYS_* implementations in NtXxx functions with proper
 * NTSTATUS returns and SSDT_HANDLER signatures. Each function is registered
 * at the SSDT index defined in service_numbers.h.
 *
 *: existing SYS_* wrappers with NtXxx naming and NTSTATUS returns.
 *: proper NtCreateFile/NtOpenFile/NtReadFile/NtWriteFile/NtClose via OB.
 * The INT 0x80 handler continues to work for backward compatibility.
 * ============================================================================ */

#include "kernel/nt/nt_syscall.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/nt_sync.h"   /* NT_IO_COMPLETION: the Event of a native I/O call */
#include "kernel/nt/service_numbers.h"
#include "kernel/sched/syscall.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/test/test_usermode.h"  /* test_usermode_capture_start/_byte/_end -- KERNEL_TESTS
                                          * no-op in release builds */
#include "kernel/nt/pledge.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/timer.h"
#include "kernel/acpi.h"
#include "kernel/smbios.h"
#include "kernel/nt/zw.h"
#include "kernel/security/privileges.h"  /* SeSinglePrivilegeCheck + privilege LUIDs */
#include "kernel/cpu_security.h"
#include "kernel/config.h"     /* SystemKernelConfigInformation snapshot source */
#include "kernel/tunables.h"   /* tunable count + lock phase for the config query */
#include "kernel/feature.h"    /* feature count for the config query */
#include "kernel/nt/sysconfig_info.h" /* SYSTEM_KERNEL_CONFIG_INFORMATION ABI */
#include "kernel/nt/nls_syscall_info.h" /* SYSTEM_NLS_INFORMATION ABI */
#include "kernel/nt/knf_syscall_info.h" /* SYSTEM_NOTIFICATION_INFORMATION ABI */
#include "kernel/nt/quota_pressure_info.h" /* SYSTEM_RESOURCE_PRESSURE_INFORMATION ABI */
#include "kernel/nt/attest_syscall_info.h" /* SystemAttestationReportInformation */
#include "kernel/sched/mutex.h"
#include "kernel/tpm_attest_report.h"       /* tpm_attest_report_snapshot */
#include "kernel/security/sid.h"            /* SeBuiltinAdministratorsSid */
#include "kernel/quota/quota_stall.h"  /* stall telemetry snapshot source */

/* The wire row count and the kernel domain count are two independent
 * declarations of the same fact. Pinning them together means adding a fourth
 * stall domain is a compile error here rather than a silently truncated class
 * that reports three of four resources. */
_Static_assert(SYSTEM_RESOURCE_PRESSURE_DOMAIN_COUNT == QUOTA_STALL_DOMAIN_COUNT,
    "resource-pressure row count must match quota_stall_domain_t");
_Static_assert(SYSTEM_RESOURCE_PRESSURE_WINDOW_COUNT == QUOTA_STALL_WINDOW_COUNT,
    "resource-pressure window count must match quota_stall_window_t");
#include "kernel/knf/knf.h"             /* KNF diagnostics counters */
#include "kernel/nt/nls.h"             /* nls_get_version */
#include "kernel/nt/nls_cp.h"          /* nls_cp_get_acp / nls_cp_get_oemcp */
#include "kernel/nt/nls_locale.h"      /* nls_locale_get_system / _user */
#include "kernel/nt/nt_misc.h"         /* nt_locale_get_ui_language / _install */
#include "kernel/policy_lock.h"       /* kernel_lockdown_level_get */

extern void *memcpy(void *dst, const void *src, uint64_t n);
extern void *memset(void *s, int c, uint64_t n);
#include "kernel/ipc/pipe.h"
#include "kernel/ipc/shmem.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_file.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/heap.h"
#include "kernel/smp.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/serial.h"
#include "desktop/terminal.h"

/* ---- Helper: extract path from OBJECT_ATTRIBUTES into a bounded buffer ----
 * The ObjectName Buffer carries an ASCII path in this codebase's ASCII-in-char
 * convention (see the note in nt_file.c and test_alpc.c). The copy is bounded
 * by BOTH the declared Length and the output buffer so a non-NUL-terminated or
 * oversized Buffer cannot overread. The full UTF-16-vs-ASCII decode-convention
 * unification across the NT file-path surface is tracked in TODO-12. */
static NTSTATUS oa_extract_path(OBJECT_ATTRIBUTES *uoa, char *out, uint32_t out_size)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;
    const char *src;
    uint32_t max, i;
    NTSTATUS st;

    if (!uoa || !out || out_size == 0)
        return STATUS_INVALID_PARAMETER;
    /* The attributes, the name and its bytes are the caller's: each is copied
     * once, by previous mode, and only the copy is read. */
    st = nt_get(&oa, uoa, sizeof(oa));
    if (!NT_SUCCESS(st))
        return st;
    if (!oa.ObjectName)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&name, oa.ObjectName, sizeof(name));
    if (!NT_SUCCESS(st))
        return st;
    if (!name.Buffer)
        return STATUS_INVALID_PARAMETER;

    src = (const char *)name.Buffer;
    /* Length is the authoritative declared byte count. Validate it against
     * MaximumLength, then REJECT (never truncate) a name that will not fit --
     * a silent truncation would alias an overlong name to a shorter existing
     * object. A zero Length is an empty name (Buffer never scanned) -> caller
     * maps that to OBJECT_NAME_NOT_FOUND. */
    max = (uint32_t)name.Length;
    if (max > (uint32_t)name.MaximumLength)
        return STATUS_OBJECT_NAME_INVALID;
    if (max > out_size - 1)
        return STATUS_NAME_TOO_LONG;
    st = nt_get(out, src, max);
    if (!NT_SUCCESS(st))
        return st;
    for (i = 0; i < max && out[i]; i++)
        ;
    out[i] = '\0';

    /* Strip \??\ prefix (NT device namespace -> drive letter) in place. */
    if (out[0] == '\\' && out[1] == '?' && out[2] == '?' && out[3] == '\\') {
        uint32_t j = 0;
        for (i = 4; out[i]; i++)
            out[j++] = out[i];
        out[j] = '\0';
    }
    return STATUS_SUCCESS;
}

/* The pledge and unveil gate of a native open, on the VFS flags the open
 * will use: a pledge violation, then an unveiled path missing a needed
 * permission. */
NTSTATUS nt_file_open_gate(struct task *t, const char *path, uint32_t vfs_flags)
{
    NTSTATUS pr = pledge_check_file(t, vfs_flags);

    if (pr != STATUS_SUCCESS)
        return pr;
    return unveil_check(t, path, unveil_perms_for_vfs(vfs_flags));
}

/* ---- Helper: map CreateDisposition to VFS flags ------------------------ */
uint32_t nt_file_disposition_to_vfs(uint32_t disp, uint32_t access, uint32_t options)
{
    uint32_t vfs = 0;

    /* Reading, writing, appending and deleting, by generic or specific
     * right; an open that asks for none of them (attributes only) reads.
     * Appending alone (VFS_O_APPEND) is not writing: it may not replace or
     * truncate a byte, but shares as a writer. */
    if (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA))
        vfs |= VFS_O_READ;
    if (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA))
        vfs |= VFS_O_WRITE;
    if (access & FILE_APPEND_DATA)
        vfs |= VFS_O_APPEND;
    if (access & (DELETE | GENERIC_ALL))
        vfs |= VFS_O_DELETE;
    if (!(vfs & (VFS_O_READ | VFS_O_WRITE | VFS_O_APPEND | VFS_O_DELETE)))
        vfs |= VFS_O_READ;

    switch (disp) {
    case FILE_OPEN:         /* must exist */
        break;
    case FILE_CREATE:       /* must NOT exist -- create, exclusively */
        vfs |= VFS_O_CREATE | VFS_O_EXCL;
        break;
    case FILE_OPEN_IF:      /* open or create */
        vfs |= VFS_O_CREATE;
        break;
    case FILE_SUPERSEDE:    /* replace or create: as a delete, not a write */
        vfs |= VFS_O_CREATE | VFS_O_TRUNC | VFS_O_SUPERSEDE | VFS_O_NONDIR;
        break;
    case FILE_OVERWRITE:    /* must exist, truncate */
        vfs |= VFS_O_TRUNC | VFS_O_NONDIR;
        break;
    case FILE_OVERWRITE_IF: /* truncate or create */
        vfs |= VFS_O_CREATE | VFS_O_TRUNC | VFS_O_NONDIR;
        break;
    }

    if (options & FILE_DELETE_ON_CLOSE)
        vfs |= VFS_O_DELETE_ON_CLOSE;
    if (options & FILE_DIRECTORY_FILE)
        vfs |= VFS_O_DIRECTORY;
    if (options & FILE_NON_DIRECTORY_FILE)
        vfs |= VFS_O_NOTDIR;

    return vfs;
}

/* ---- Native I/O through a kernel buffer ----------------------------------
 * The caller's buffer is never handed to a filesystem, a pipe or a console:
 * each call moves its bytes through a kernel buffer of at most NT_IO_CHUNK,
 * copied by previous mode (nt_get / nt_put), so a caller's bad or vanishing
 * page costs that call STATUS_ACCESS_VIOLATION and never faults a lock holder.
 * ----------------------------------------------------------------------- */
#define NT_IO_CHUNK (64u * 1024u)
#define NT_IO_PAGE  4096u   /* kmalloc serves up to one page; pmm_alloc_run beyond */

static uint8_t *nt_io_buf_get(uint64_t len, uint32_t *size_out)
{
    uint32_t n = len < NT_IO_CHUNK ? (uint32_t)len : NT_IO_CHUNK;
    uint8_t *b = (n <= NT_IO_PAGE) ? (uint8_t *)kmalloc(n)
                                  : (uint8_t *)pmm_alloc_run((n + NT_IO_PAGE - 1u) / NT_IO_PAGE);

    *size_out = b ? n : 0;
    return b;
}

static void nt_io_buf_put(uint8_t *b, uint32_t n)
{
    if (!b)
        return;
    if (n <= NT_IO_PAGE)
        kfree(b);
    else
        pmm_free_run(b, (n + NT_IO_PAGE - 1u) / NT_IO_PAGE);
}

void nt_io_buf_put_pub(void *b, uint32_t n)
{
    nt_io_buf_put((uint8_t *)b, n);
}

static uint8_t *nt_io_buf_get_tracked(uint64_t want, uint32_t *got)
{
    uint8_t *kb = nt_io_buf_get(want, got);
    uint64_t pf;
    struct thread *cur_thr;

    if (!kb)
        return (uint8_t *)0;
    pf = local_irq_save();
    cur_thr = thread_current();
    if (cur_thr) {
        cur_thr->nt_io_buf_len = *got;
        __atomic_store_n(&cur_thr->nt_io_buf, kb, __ATOMIC_RELEASE);
    }
    local_irq_restore(pf);
    return kb;
}

static void nt_io_buf_put_tracked(uint8_t *b, uint32_t n)
{
    uint64_t pf = local_irq_save();
    struct thread *cur_thr = thread_current();
    void *claimed = cur_thr
        ? __atomic_exchange_n(&cur_thr->nt_io_buf, (void *)0, __ATOMIC_ACQ_REL)
        : (void *)b;
    uint32_t len = cur_thr ? cur_thr->nt_io_buf_len : n;
    if (cur_thr)
        cur_thr->nt_io_buf_len = 0u;
    if (claimed)
        nt_io_buf_put((uint8_t *)claimed, len);
    local_irq_restore(pf);
}

/* The caller's status block, written by previous mode. It was probed before
 * the call took its Event (nt_io_prepare); one unmapped meanwhile by another
 * thread does not change what the call did, so the call returns that. */
static void nt_iosb(IO_STATUS_BLOCK *iosb, NTSTATUS status, uint64_t info)
{
    IO_STATUS_BLOCK io = { .Status = status, .Information = info };

    if (iosb)
        (void)nt_put(iosb, &io, sizeof(io));
}

/* What a transfer that moved `done` bytes and then stopped on `st` reports:
 * the stop, when nothing moved; when bytes moved, success, unless the stop was
 * the caller's own buffer, which it is told of with the count that did move. */
static NTSTATUS nt_io_result(IO_STATUS_BLOCK *iosb, NTSTATUS st, uint64_t done)
{
    if (done && st != STATUS_ACCESS_VIOLATION)
        st = STATUS_SUCCESS;
    nt_iosb(iosb, st, done);
    return st;
}

/* A VFS transfer's failure: a node that cannot do it is the wrong kind of
 * file, any other failure is the device's. */
static NTSTATUS nt_io_vfs_error(const struct vfs_node *node, int writing)
{
    if (!node->ops || !(writing ? (void *)node->ops->write : (void *)node->ops->read))
        return STATUS_INVALID_DEVICE_REQUEST;
    return STATUS_IO_DEVICE_ERROR;
}

/* Atomically look up, validate access, pin via ObReferenceObjectSafe, and
 * register FILE_OBJECT in cur_thr->nt_io_pinned_file under local_irq_save so
 * concurrent NtClose cannot free the object while I/O holds pos_lock, and
 * cancellation releases the pin cleanly without leaking. */
static FILE_OBJECT *nt_io_file_pin(HANDLE fd, int want_pipe_end, uint32_t want_vfs_access)
{
    uint64_t pf = local_irq_save();
    struct thread *cur_thr = thread_current();
    HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(&task_current()->handle_table, fd);
    void *body = entry ? entry->object : (void *)0;
    FILE_OBJECT *fo;

    if (!body || OB_HEADER_FROM_BODY(body)->type != ObpFileType) {
        local_irq_restore(pf);
        return (FILE_OBJECT *)0;
    }
    fo = (FILE_OBJECT *)body;
    if (fo->pipe_id < 0 && !fo->vfs_node) {
        local_irq_restore(pf);
        return (FILE_OBJECT *)0;
    }
    if (fo->pipe_id >= 0 ? fo->pipe_end != want_pipe_end
                         : !ob_file_handle_may(entry, want_vfs_access)) {
        local_irq_restore(pf);
        return (FILE_OBJECT *)0;
    }
    if (ObReferenceObjectSafe(body) != 0) {
        local_irq_restore(pf);
        return (FILE_OBJECT *)0;
    }
    __atomic_add_fetch(&fo->active_io, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&fo->close_pending, __ATOMIC_ACQUIRE) != 0u) {
        ob_file_io_end(fo);
        ObDereferenceObject(body);
        local_irq_restore(pf);
        return (FILE_OBJECT *)0;
    }
    if (cur_thr)
        __atomic_store_n(&cur_thr->nt_io_pinned_file, body, __ATOMIC_RELEASE);
    local_irq_restore(pf);
    return fo;
}

static void nt_io_file_unpin(FILE_OBJECT *fo)
{
    uint64_t pf = local_irq_save();
    struct thread *cur_thr = thread_current();
    void *claimed = cur_thr
        ? __atomic_exchange_n(&cur_thr->nt_io_pinned_file, (void *)0, __ATOMIC_ACQ_REL)
        : (void *)fo;
    if (claimed) {
        ob_file_io_end((FILE_OBJECT *)claimed);
        ObDereferenceObject(claimed);
    }
    local_irq_restore(pf);
}

/* ---- NtCreateFile / NtOpenFile ------------------------------------------
 * The open both services make, once their native arguments are checked.
 * ShareAccess is the open's share reservation; FileAttributes are checked by
 * the services and applied once the VFS create takes them.
 * ----------------------------------------------------------------------- */
#ifdef KERNEL_TESTS
static int s_create_test_fail_put;

void nt_create_test_fail_delivery(int on)
{
    __atomic_store_n(&s_create_test_fail_put, on ? 1 : 0, __ATOMIC_RELEASE);
}
#endif

/* The status of an open the VFS refused (vfs_err, VFS_OPEN_E*), or of one
 * that had no object or handle to give (0). */
static NTSTATUS nt_open_refusal_status(int vfs_err)
{
    switch (vfs_err) {
    case 0:                 return STATUS_INSUFFICIENT_RESOURCES;
    case VFS_OPEN_ENOENT:   return STATUS_OBJECT_NAME_NOT_FOUND;
    case VFS_OPEN_EEXIST:   return STATUS_OBJECT_NAME_COLLISION;
    case VFS_OPEN_EACCES:   return STATUS_ACCESS_DENIED;
    case VFS_OPEN_EDELETE:  return STATUS_DELETE_PENDING;
    case VFS_OPEN_ESHARE:   return STATUS_SHARING_VIOLATION;
    case VFS_OPEN_ENOSLOT:  return STATUS_INSUFFICIENT_RESOURCES;
    case VFS_OPEN_EROFS:    return STATUS_MEDIA_WRITE_PROTECTED;
    case VFS_OPEN_ENOTDIR:  return STATUS_NOT_A_DIRECTORY;
    case VFS_OPEN_EISDIR:   return STATUS_FILE_IS_A_DIRECTORY;
    default:                return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS nt_create_file(HANDLE *out_handle, ACCESS_MASK access,
                               OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *iosb,
                               uint32_t share, uint32_t disposition, uint32_t options,
                               uint32_t attributes)
{
    const char *path;
    char raw_path[VFS_MAX_PATH];
    char resolved_path[VFS_MAX_PATH];
    uint32_t vfs_flags;
    int existed, created;
    HANDLE h;
    FILE_OBJECT *fo;
    int vfs_err;
    NTSTATUS ep;

    if (!out_handle || !oa)
        return STATUS_INVALID_PARAMETER;
    /* The handle and the status block (required, as on NT) are probed
     * before anything is opened, created or truncated, so a caller that
     * cannot be told is refused untouched. */
    ep = ProbeForWriteIfUser(out_handle, sizeof(*out_handle), 1);
    if (NT_SUCCESS(ep))
        ep = iosb ? ProbeForWriteIfUser(iosb, sizeof(*iosb), 1) : STATUS_ACCESS_VIOLATION;
    if (!NT_SUCCESS(ep))
        return ep;
    /* Delete-on-close is a delete: the caller must ask for DELETE (NT
     * refuses the parameters before any file is looked at). */
    if ((options & FILE_DELETE_ON_CLOSE) && !(access & (DELETE | GENERIC_ALL)))
        return STATUS_INVALID_PARAMETER;
    /* A directory is asked for only to open or create one, never as a file
     * as well, as IoCreateFile checks. */
    if ((options & FILE_DIRECTORY_FILE) &&
        ((options & FILE_NON_DIRECTORY_FILE) ||
         (disposition != FILE_CREATE && disposition != FILE_OPEN && disposition != FILE_OPEN_IF)))
        return STATUS_INVALID_PARAMETER;

    ep = oa_extract_path(oa, raw_path, sizeof(raw_path));
    if (ep != STATUS_SUCCESS)
        return ep;
    if (!raw_path[0])
        return STATUS_OBJECT_NAME_NOT_FOUND;

    /* Resolve relative paths against the caller's cwd (absolute paths pass
     * through unchanged, still normalized). vfs_open stays absolute-only. */
    if (task_resolve_path(raw_path, resolved_path, sizeof(resolved_path)) != 0)
        return STATUS_OBJECT_PATH_INVALID;
    path = resolved_path;

    vfs_flags = nt_file_disposition_to_vfs(disposition, access, options);
    _Static_assert(FILE_SHARE_READ == VFS_SHARE_READ && FILE_SHARE_WRITE == VFS_SHARE_WRITE &&
                   FILE_SHARE_DELETE == VFS_SHARE_DELETE, "native and VFS share bits agree");
    vfs_flags |= ((share & 0x07u) << 8) | VFS_O_SHARE_EXACT;
    /* An overwrite or supersede carries the caller's attributes: the file
     * keeps hidden and system only for a caller who names them, and takes
     * the attributes asked for with FILE_ATTRIBUTE_ARCHIVE, as on NT. */
    _Static_assert(FILE_ATTRIBUTE_READONLY == VFS_ATTR_READONLY && FILE_ATTRIBUTE_HIDDEN == VFS_ATTR_HIDDEN &&
                   FILE_ATTRIBUTE_SYSTEM == VFS_ATTR_SYSTEM && FILE_ATTRIBUTE_ARCHIVE == VFS_ATTR_ARCHIVE,
                   "native and VFS attribute bits agree");
    if (vfs_flags & VFS_O_TRUNC)
        vfs_flags |= VFS_O_NTATTRS |
                     ((attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                     FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE))
                      << VFS_O_ATTR_SHIFT);

    /* pledge/unveil gate (user-originated calls only), BEFORE any side effect.
     * pledge_check_file returns STATUS_PLEDGE_VIOLATION -> the SSDT dispatcher
     * terminates the process after this handler returns; unveil_check returns
     * STATUS_ACCESS_DENIED (no termination). */
    if (pledge_user_mode()) {
        NTSTATUS pr = nt_file_open_gate(task_current(), path, vfs_flags);
        if (pr != STATUS_SUCCESS)
            return pr;
    }

    /* One walk decides it: the open reports whether it made the file (for
     * IOSB Information), a FILE_CREATE of an existing name collides
     * (VFS_O_EXCL) and a FILE_OPEN or FILE_OVERWRITE of a missing one is
     * not found, with no separate lookup first. */

    /* Use ob_create_file_handle for the open+wrap+handle allocation */
    /* The handle is made and delivered before the open truncates the file
     * or makes it delete-pending, so a call that fails changes neither. */
    h = ob_file_open_uncommitted(path, vfs_flags, &fo, &vfs_err, &created);
    existed = !created;
    if (h == INVALID_HANDLE_VALUE) {
        NTSTATUS fst = nt_open_refusal_status(vfs_err);

        /* The VFS says why, so a FILE_CREATE another creator won since the
         * probe collides even if that file is gone again by now. */
        nt_iosb(iosb, fst, fst == STATUS_OBJECT_NAME_COLLISION ? FILE_EXISTS
                           : fst == STATUS_OBJECT_NAME_NOT_FOUND ? FILE_DOES_NOT_EXIST : 0);
        return fst;
    }
    /* A directory is never overwritten or superseded: VFS_O_NONDIR makes
     * the VFS refuse it as a collision (FILE_EXISTS above), as FastFAT's
     * open of an existing directory does, before a driver's open policy. */

    {
        uint64_t info;

#ifdef KERNEL_TESTS
        if (__atomic_exchange_n(&s_create_test_fail_put, 0, __ATOMIC_ACQ_REL))
            ep = STATUS_ACCESS_VIOLATION;
        else
#endif
            ep = nt_put(out_handle, &h, sizeof(h));
        if (!NT_SUCCESS(ep)) {
            /* The caller never learned the handle: it is closed, not left,
             * and the status block says so. */
            (void)ObpFreeHandle(&task_current()->handle_table, h);
            ObDereferenceObject(fo);
            nt_iosb(iosb, ep, 0);
            return ep;
        }
        {
            int crc = ob_file_commit(fo);

            if (crc != 0) {
                /* The truncate failed, or the file took hidden or system
                 * since the open checked it: the handle the caller was
                 * given is closed and its slot cleared. */
                HANDLE none = 0;
                NTSTATUS cst = crc == -VFS_OPEN_EACCES ? STATUS_ACCESS_DENIED : STATUS_UNSUCCESSFUL;

                (void)ObpFreeHandle(&task_current()->handle_table, h);
                ObDereferenceObject(fo);
                (void)nt_put(out_handle, &none, sizeof(none));
                nt_iosb(iosb, cst, 0);
                return cst;
            }
        }
        ObDereferenceObject(fo);
        switch (disposition) {
        case FILE_SUPERSEDE:
            info = existed ? FILE_SUPERSEDED : FILE_CREATED;
            break;
        case FILE_CREATE:
            info = FILE_CREATED;
            break;
        case FILE_OPEN_IF:
            info = existed ? FILE_OPENED : FILE_CREATED;
            break;
        case FILE_OVERWRITE:
            info = FILE_OVERWRITTEN;
            break;
        case FILE_OVERWRITE_IF:
            info = existed ? FILE_OVERWRITTEN : FILE_CREATED;
            break;
        default:   /* FILE_OPEN */
            info = FILE_OPENED;
            break;
        }
        nt_iosb(iosb, STATUS_SUCCESS, info);
    }
    return STATUS_SUCCESS;
}

/* NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
 *              AllocationSize*, FileAttributes, ShareAccess, CreateDisposition,
 *              CreateOptions, EaBuffer, EaLength): SSDT 0x0010.
 * AllocationSize is a hint and is read but not applied; no file system here
 * keeps extended attributes, so an EA buffer is refused as NTFS-less Windows
 * volumes refuse it. */
static NTSTATUS NtCreateFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                     uint64_t a4, uint64_t a5, uint64_t a6,
                                     uint64_t a7, uint64_t a8, uint64_t a9,
                                     uint64_t a10, uint64_t a11)
{
    uint32_t attributes = (uint32_t)a6;
    uint32_t share = (uint32_t)a7;
    uint32_t disposition = (uint32_t)a8;
    uint32_t options = (uint32_t)a9;

    if ((attributes & ~(uint32_t)FILE_ATTRIBUTE_VALID_FLAGS) ||
        (share & ~(uint32_t)FILE_SHARE_VALID_FLAGS) ||
        disposition > FILE_MAXIMUM_DISPOSITION ||
        (options & ~(uint32_t)FILE_VALID_OPTION_FLAGS))
        return STATUS_INVALID_PARAMETER;
    if (a5) {
        uint64_t hint;
        NTSTATUS st = nt_get(&hint, (const void *)a5, sizeof(hint));
        if (!NT_SUCCESS(st))
            return st;
        if ((int64_t)hint < 0)
            return STATUS_INVALID_PARAMETER;
    }
    if (a10 && (uint32_t)a11)
        return STATUS_EAS_NOT_SUPPORTED;
    return nt_create_file((HANDLE *)a1, (ACCESS_MASK)a2, (OBJECT_ATTRIBUTES *)a3,
                          (IO_STATUS_BLOCK *)a4, share, disposition, options, attributes);
}

/* NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
 *            ShareAccess, OpenOptions): SSDT 0x0011, NtCreateFile's FILE_OPEN. */
static NTSTATUS NtOpenFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6)
{
    uint32_t share = (uint32_t)a5;
    uint32_t options = (uint32_t)a6;

    if ((share & ~(uint32_t)FILE_SHARE_VALID_FLAGS) ||
        (options & ~(uint32_t)FILE_VALID_OPTION_FLAGS))
        return STATUS_INVALID_PARAMETER;
    return nt_create_file((HANDLE *)a1, (ACCESS_MASK)a2, (OBJECT_ATTRIBUTES *)a3,
                          (IO_STATUS_BLOCK *)a4, share, FILE_OPEN, options, 0);
}

#ifdef KERNEL_TESTS
static void (*volatile s_file_io_test_pause)(void);

void nt_file_io_test_pause(void (*fn)(void))
{
    __atomic_store_n(&s_file_io_test_pause, fn, __ATOMIC_RELEASE);
}

static void nt_file_io_pause(void)
{
    void (*pause)(void) = __atomic_load_n(&s_file_io_test_pause, __ATOMIC_ACQUIRE);

    if (pause)
        pause();
}
#else
static inline void nt_file_io_pause(void) {}
#endif

/* ---- NtWriteFile --------------------------------------------------------
 * The write of SSDT 0x0013 (file, pipe or stdout), once its Event is taken:
 * a1 = HANDLE, a2 = IO_STATUS_BLOCK*, a3 = buffer, a4 = length,
 * a5 = LARGE_INTEGER* ByteOffset (NULL or FILE_USE_FILE_POINTER_POSITION: the
 * handle's position; FILE_WRITE_TO_END_OF_FILE: the end of the file).
 * A file write is one step against every other write of the node: the end is
 * chosen and every chunk written under its write_lock (vfs_write_begin).
 * ----------------------------------------------------------------------- */
static NTSTATUS nt_write_file(uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, const uint64_t *byte_offset)
{
    HANDLE fd = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    const uint8_t *ubuf = (const uint8_t *)a3;
    uint64_t len = a4;
    uint64_t done = 0;
    uint8_t *kb;
    uint32_t kn;
    NTSTATUS st = STATUS_SUCCESS;

    /* A zero-length write still needs a handle that may write: the check
     * comes first, and only then does nothing succeed. */
    if ((!ubuf || len == 0) && fd == (HANDLE)STDOUT_FD) {
        nt_iosb(iosb, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    if (fd != (HANDLE)STDOUT_FD) {
        FILE_OBJECT *fo = nt_io_file_pin(fd, PIPE_WRITE, VFS_O_WRITE);
        uint64_t pos = 0;
        int to_end = 0;

        if (!fo)
            goto bad_handle;

        if (!ubuf || len == 0) {
            nt_io_file_unpin(fo);
            nt_iosb(iosb, STATUS_SUCCESS, 0);
            return STATUS_SUCCESS;
        }
        kb = nt_io_buf_get_tracked(len, &kn);
        if (!kb) {
            nt_io_file_unpin(fo);
            nt_iosb(iosb, STATUS_INSUFFICIENT_RESOURCES, 0);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (fo->pipe_id >= 0) {
            int32_t pipe_id = __atomic_load_n(&fo->pipe_id, __ATOMIC_ACQUIRE);
            if (pipe_id < 0) {
                st = STATUS_PIPE_BROKEN;
            } else {
                while (done < len) {
                    uint32_t n = (len - done < kn) ? (uint32_t)(len - done) : kn;
                    int32_t w;

                    st = nt_get(kb, ubuf + done, n);
                    if (!NT_SUCCESS(st))
                        break;
                    w = pipe_write(pipe_id, kb, n);
                    if (w < 0) {
                        st = STATUS_PIPE_BROKEN;
                        break;
                    }
                    done += (uint64_t)w;
                    if ((uint32_t)w < n)
                        break;
                }
            }
        } else {
            struct vfs_node *node;
            int held;

            /* The position is chosen, written at and moved as one step of
             * this file object (pos_lock), then of the node (write_lock).
             * Re-check fo->vfs_node under pos_lock so a concurrent last close
             * cannot leave us operating on a cleared node. */
            mutex_lock(&fo->pos_lock);
            node = __atomic_load_n(&fo->vfs_node, __ATOMIC_ACQUIRE);
            if (!node) {
                mutex_unlock(&fo->pos_lock);
                nt_io_buf_put_tracked(kb, kn);
                nt_io_file_unpin(fo);
                goto bad_handle;
            }
            held = vfs_write_begin(node);
            pos = fo->offset;
            if (byte_offset && *byte_offset == FILE_WRITE_TO_END_OF_FILE)
                to_end = 1;
            else if (byte_offset && *byte_offset != FILE_USE_FILE_POINTER_POSITION)
                pos = *byte_offset;
            if (to_end)
                pos = node->size;
            nt_file_io_pause();
            while (done < len) {
                uint32_t n = (len - done < kn) ? (uint32_t)(len - done) : kn;
                int w;

                if (!vfs_offset_ok(pos + done)) {
                    st = STATUS_INVALID_PARAMETER;
                    break;
                }
                st = nt_get(kb, ubuf + done, n);
                if (!NT_SUCCESS(st))
                    break;
                w = vfs_write_held(node, (uint32_t)(pos + done), n, kb);
                if (w < 0) {
                    st = nt_io_vfs_error(node, 1);
                    break;
                }
                done += (uint64_t)w;
                if ((uint32_t)w < n)
                    break;
            }
            vfs_write_end(node, held);
            if (done)
                fo->offset = pos + done;
            mutex_unlock(&fo->pos_lock);
        }
        nt_io_buf_put_tracked(kb, kn);
        nt_io_file_unpin(fo);
        if (done)
            task_acct_note_write_io(task_current(), done);
        return nt_io_result(iosb, st, done);
bad_handle:
        nt_iosb(iosb, STATUS_INVALID_HANDLE, 0);
        return STATUS_INVALID_HANDLE;
    }

    /* stdout: echo to serial + terminal. Mirrors the legacy INT 0x80
     * SYS_WRITE path in syscall.c exactly (capture pipeline first, raw serial
     * fallback only when capture declines) so a test binary reaching stdout
     * through EITHER ABI gets the same source-level framing. cap_ctx is a
     * local on this call's own stack; see test_usermode.h for why it is not
     * on struct task. The text ends at its first NUL. */
    kb = nt_io_buf_get(len, &kn);
    if (!kb) {
        nt_iosb(iosb, STATUS_INSUFFICIENT_RESOURCES, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    {
        struct utest_capture_ctx cap_ctx;
        int end = 0;

        test_usermode_capture_start(&cap_ctx);
        while (done < len && !end) {
            uint32_t n = (len - done < kn) ? (uint32_t)(len - done) : kn;
            uint32_t i;

            st = nt_get(kb, ubuf + done, n);
            if (!NT_SUCCESS(st))
                break;
            for (i = 0; i < n; i++) {
                char c = (char)kb[i];

                if (c == '\0') {
                    end = 1;
                    break;
                }
                if (terminal_is_open())
                    terminal_putchar(c);
                if (!test_usermode_capture_byte(&cap_ctx, c))
                    serial_putchar(c);
            }
            done += i;
        }
        test_usermode_capture_end(&cap_ctx);
    }
    nt_io_buf_put(kb, kn);
    return nt_io_result(iosb, st, done);
}

/* One character of console input, or 0 when none is waiting. */
static char nt_stdin_trygetchar(void)
{
    char c;

    if (terminal_is_open())
        return terminal_trygetchar();
    c = keyboard_trygetchar();
    return c ? c : serial_trygetchar();
}

/* ---- NtReadFile ---------------------------------------------------------
 * The read of SSDT 0x0012 (file, pipe or stdin), once its Event is taken:
 * a1 = HANDLE, a2 = IO_STATUS_BLOCK*, a3 = buffer, a4 = length,
 * a5 = LARGE_INTEGER* ByteOffset (NULL or FILE_USE_FILE_POINTER_POSITION: the
 * handle's position).
 * ----------------------------------------------------------------------- */
static NTSTATUS nt_read_file(uint64_t a1, uint64_t a2, uint64_t a3,
                             uint64_t a4, const uint64_t *byte_offset)
{
    HANDLE fd = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    uint8_t *ubuf = (uint8_t *)a3;
    uint64_t len = a4;
    uint64_t done = 0;
    uint8_t *kb;
    uint32_t kn;
    NTSTATUS st = STATUS_SUCCESS;

    /* A zero-length read still needs a handle that may read: the check comes
     * first, and only then does nothing succeed. */
    if ((!ubuf || len == 0) && fd == (HANDLE)STDIN_FD) {
        nt_iosb(iosb, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    if (fd != (HANDLE)STDIN_FD) {
        FILE_OBJECT *fo = nt_io_file_pin(fd, PIPE_READ, VFS_O_READ);
        uint64_t pos;

        if (!fo)
            goto bad_handle;
        if (!ubuf || len == 0) {
            nt_io_file_unpin(fo);
            nt_iosb(iosb, STATUS_SUCCESS, 0);
            return STATUS_SUCCESS;
        }
        kb = nt_io_buf_get_tracked(len, &kn);
        if (!kb) {
            nt_io_file_unpin(fo);
            nt_iosb(iosb, STATUS_INSUFFICIENT_RESOURCES, 0);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (fo->pipe_id >= 0) {
            int32_t pipe_id = __atomic_load_n(&fo->pipe_id, __ATOMIC_ACQUIRE);
            /* A pipe read returns what is there once the first byte is: one
             * buffer's worth. */
            int32_t r = (pipe_id >= 0) ? pipe_read(pipe_id, kb, kn) : -1;

            if (r < 0) {
                st = STATUS_PIPE_BROKEN;
            } else if (r > 0) {
                st = nt_put(ubuf, kb, (uint32_t)r);
                if (NT_SUCCESS(st))
                    done = (uint64_t)r;
            }
        } else {
            struct vfs_node *node;

            /* Choosing the position, reading and moving it are one step of
             * the file object (pos_lock). Re-check fo->vfs_node under pos_lock
             * so a concurrent last close cannot leave us reading a cleared node. */
            mutex_lock(&fo->pos_lock);
            node = __atomic_load_n(&fo->vfs_node, __ATOMIC_ACQUIRE);
            if (!node) {
                mutex_unlock(&fo->pos_lock);
                nt_io_buf_put_tracked(kb, kn);
                nt_io_file_unpin(fo);
                goto bad_handle;
            }
            pos = fo->offset;
            if (byte_offset && *byte_offset != FILE_USE_FILE_POINTER_POSITION)
                pos = *byte_offset;
            if (!vfs_offset_ok(pos))
                st = STATUS_INVALID_PARAMETER;
            nt_file_io_pause();
            while (NT_SUCCESS(st) && done < len && vfs_offset_ok(pos + done)) {
                uint32_t n = (len - done < kn) ? (uint32_t)(len - done) : kn;
                int r = vfs_read(node, (uint32_t)(pos + done), n, kb);

                if (r < 0) {
                    st = nt_io_vfs_error(node, 0);
                    break;
                }
                if (r == 0)
                    break;
                st = nt_put(ubuf + done, kb, (uint32_t)r);
                if (!NT_SUCCESS(st))
                    break;
                done += (uint64_t)r;
                if ((uint32_t)r < n)
                    break;
            }
            /* Only bytes the caller received move the handle: a read that
             * ends in STATUS_END_OF_FILE leaves it where it was. */
            if (done)
                fo->offset = pos + done;
            else if (NT_SUCCESS(st))
                st = STATUS_END_OF_FILE;
            mutex_unlock(&fo->pos_lock);
        }
        nt_io_buf_put_tracked(kb, kn);
        nt_io_file_unpin(fo);
        if (done)
            task_acct_note_read_io(task_current(), done);
        return nt_io_result(iosb, st, done);
bad_handle:
        nt_iosb(iosb, STATUS_INVALID_HANDLE, 0);
        return STATUS_INVALID_HANDLE;
    }

    /* stdin: allocate cancellation-tracked kb BEFORE consuming the first byte
     * so OOM never discards queued input and cancelling a blocked reader frees
     * kb via sched_thread_cleanup_wait_state. */
    kb = nt_io_buf_get_tracked(len, &kn);
    if (!kb) {
        nt_iosb(iosb, STATUS_INSUFFICIENT_RESOURCES, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (;;) {
        char c = nt_stdin_trygetchar();
        if (c != 0) {
            kb[done++] = (uint8_t)c;
            break;
        }
        /* Block off the run queue for a short monotonic interval instead of
         * busy-yielding at level 20 so lower-priority threads (21..39) always
         * make progress while stdin is idle. */
        {
            static event_t s_nt_stdin_dummy_ev =
                EVENT_INIT("nt_stdin_poll", EVENT_AUTO_RESET, 0);
            (void)event_wait_timeout(&s_nt_stdin_dummy_ev, 5u);
        }
    }
    while (done < kn) {
        char c = nt_stdin_trygetchar();

        if (c == 0)
            break;
        kb[done++] = (uint8_t)c;
    }
    st = nt_put(ubuf, kb, done);
    nt_io_buf_put_tracked(kb, kn);
    if (!NT_SUCCESS(st)) {
        nt_iosb(iosb, st, 0);
        return st;
    }
    nt_iosb(iosb, STATUS_SUCCESS, done);
    return STATUS_SUCCESS;
}

/* The optional ninth argument of NtReadFile and NtWriteFile, PULONG Key:
 * fetched when present, so a bad pointer fails the call before the event is
 * touched or a byte moves. A key has no effect until locks are owned by open
 * and key (the VFS semantics roadmap: lock ownership by open and key). */
static NTSTATUS nt_io_key_read(uint64_t key_ptr)
{
    uint32_t key;

    if (!key_ptr)
        return STATUS_SUCCESS;
    return nt_get(&key, (const void *)(uintptr_t)key_ptr, sizeof(key));
}

/* What a native read or write checks before its Event is taken, as Windows
 * does: the status block and the buffer are the caller's to write and to
 * read (or write), and ByteOffset is copied in once. A call refused here
 * touches neither the Event nor the status block. *pos_ptr is NULL without
 * a ByteOffset, else `pos`. */
static NTSTATUS nt_io_prepare(uint64_t iosb, uint64_t buf, uint32_t len, uint64_t byte_offset,
                              int is_write, uint64_t *pos, const uint64_t **pos_ptr)
{
    NTSTATUS st = STATUS_SUCCESS;

    *pos_ptr = (const uint64_t *)0;
    /* The status block is required, and a buffer is whenever Length is not
     * zero, as on Windows: a call that could not report its result, or that
     * names no bytes to move, is refused before it takes the Event. */
    if (!iosb || (len && !buf))
        return STATUS_ACCESS_VIOLATION;
    st = ProbeForWriteIfUser((void *)(uintptr_t)iosb, sizeof(IO_STATUS_BLOCK), 4);
    if (NT_SUCCESS(st) && len)
        st = is_write ? ProbeForReadTouchIfUser((const void *)(uintptr_t)buf, len, 1)
                      : ProbeForWriteIfUser((void *)(uintptr_t)buf, len, 1);
    if (NT_SUCCESS(st) && byte_offset) {
        st = nt_get(pos, (const void *)(uintptr_t)byte_offset, sizeof(*pos));
        if (NT_SUCCESS(st))
            *pos_ptr = pos;
    }
    return st;
}

/* NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 *            Buffer, Length, ByteOffset*, Key): SSDT 0x0012.
 * NtWriteFile takes the same nine: SSDT 0x0013. The call completes before it
 * returns, so its Event is cleared before the transfer and set after it. Key
 * names a byte-range lock the transfer may pass; the VFS does not refuse I/O
 * on a locked range yet (lock ownership by open and key), so it has no effect. */
static NTSTATUS NtReadFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6,
                                   uint64_t a7, uint64_t a8, uint64_t a9)
{
    NT_IO_COMPLETION done;
    NTSTATUS st;

    uint64_t pos;
    const uint64_t *pos_ptr;

    (void)a4;
    st = nt_io_key_read(a9);
    if (NT_SUCCESS(st))
        st = nt_io_prepare(a5, a6, (uint32_t)a7, a8, 0, &pos, &pos_ptr);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_io_completion_begin(a2, a3, &done);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_read_file(a1, a5, a6, (uint32_t)a7, pos_ptr);
    nt_io_completion_end(&done);
    return st;
}

static NTSTATUS NtWriteFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5, uint64_t a6,
                                    uint64_t a7, uint64_t a8, uint64_t a9)
{
    NT_IO_COMPLETION done;
    NTSTATUS st;

    uint64_t pos;
    const uint64_t *pos_ptr;

    (void)a4;
    st = nt_io_key_read(a9);
    if (NT_SUCCESS(st))
        st = nt_io_prepare(a5, a6, (uint32_t)a7, a8, 1, &pos, &pos_ptr);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_io_completion_begin(a2, a3, &done);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_write_file(a1, a5, a6, (uint32_t)a7, pos_ptr);
    nt_io_completion_end(&done);
    return st;
}

/* NtTerminateProcess moved to nt_process.c */

/* ---- NtYieldExecution ---------------------------------------------------
 * SSDT 0x0044 -- wraps SYS_YIELD.
 * No arguments. Always returns STATUS_SUCCESS.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtYieldExecution(void)
{
    yield();
    return STATUS_SUCCESS;
}

/* NtWaitForSingleObject moved to nt_sync.c -- now handles all object types */

/* ---- NtQueryDirectoryFile -----------------------------------------------
 * SSDT 0x0017.
 * a1 = HANDLE (directory), a2 = IO_STATUS_BLOCK*,
 * a3 = buffer, a4 = buffer size,
 * a5 = FileInformationClass, a6 = flags (bit 0 = ReturnSingleEntry, bit 1 = RestartScan).
 *
 * Supported info classes:
 *   0 (legacy): filename-only ASCII (original S6 behavior)
 *   1: FILE_DIRECTORY_INFORMATION
 *   3: FILE_BOTH_DIR_INFORMATION
 *  37: FILE_ID_BOTH_DIR_INFORMATION
 * ----------------------------------------------------------------------- */

/* Convert VFS seconds-since-boot to FILETIME */
static FILETIME dirq_vfs_to_filetime(uint32_t secs)
{
    FILETIME base = 133800288000000000ULL;  /* 2026-01-01 in FILETIME */
    return base + (uint64_t)secs * FILETIME_TICKS_PER_SECOND;
}

/* Generate 8.3 short name from a long name (uppercase, truncated) */
static uint32_t dirq_make_short_name(const char *name, uint16_t *out)
{
    uint32_t i, len = 0;
    for (i = 0; i < 12 && name[i]; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z')
            c -= 32;
        out[i] = (uint16_t)(uint8_t)c;
        len++;
    }
    return len * 2;  /* byte count */
}

/* Directory queries through one FILE_OBJECT are serialised by its own
 * dir_lock, a mutex because the listing reads the disk; queries through
 * different objects never wait on each other. */
static mutex_t *nt_dir_query_lock_for(FILE_OBJECT *fo)
{
    return &fo->dir_lock;
}

/* The kernel buffer a query needs: one record for the legacy class 0 and for
 * a single-entry query, the caller's whole buffer otherwise. */
static uint64_t nt_dir_query_cap(uint32_t info_class, uint32_t single)
{
    if (info_class == 0)
        return 256u;
    if (single)
        return FILE_ID_BOTH_DIR_INFO_FIXED_SIZE + 2u * 255u;
    return ~(uint64_t)0;
}

/* The fewest characters a name matching `expr` can have, never fewer than
 * one. '*', '<' and the DOS '>' may match nothing anywhere; the DOS '"' may
 * match nothing only at the end of the name, so it counts as its dot once a
 * character that must be matched follows it. Scanned from the end. */
static uint32_t dirq_expr_min_chars(const char *expr)
{
    uint32_t n = 0, len = 0;
    int required_after = 0;

    while (expr[len])
        len++;
    while (len--) {
        char c = expr[len];
        if (c == '*' || c == '<' || c == '>')
            continue;
        if (c == '"' && !required_after)
            continue;
        n++;
        required_after = 1;
    }
    return n ? n : 1u;
}

/* The smallest record of `info_class` holding a name of `chars` characters,
 * or 0 for a class whose records are not sized here. */
static uint32_t dirq_min_record(uint32_t info_class, uint32_t chars)
{
    switch (info_class) {
    case FileDirectoryInformation:       return FILE_DIR_INFO_FIXED_SIZE + 2u * chars;
    case FileBothDirectoryInformation:   return FILE_BOTH_DIR_INFO_FIXED_SIZE + 2u * chars;
    case FileIdBothDirectoryInformation: return FILE_ID_BOTH_DIR_INFO_FIXED_SIZE + 2u * chars;
    default:                             return 0;
    }
}

#ifdef KERNEL_TESTS
static void (*volatile s_dir_query_test_pause)(void);
static int s_dir_query_test_fail_put;

void nt_dir_query_test_fail_delivery(void)
{
    __atomic_store_n(&s_dir_query_test_fail_put, 1, __ATOMIC_RELEASE);
}

void nt_dir_query_test_pause(void (*fn)(void))
{
    __atomic_store_n(&s_dir_query_test_pause, fn, __ATOMIC_RELEASE);
}
#endif

/* The listing itself, once the handle is resolved: the search expression,
 * RestartScan, the entries and the cursor. Holds the handle's query lock when
 * there is a handle. */
static NTSTATUS nt_query_directory_entries(FILE_OBJECT *fo, struct vfs_node *dir_node,
                                           uint8_t *buf, uint64_t buf_size,
                                           uint64_t *info_out, uint32_t info_class,
                                           uint32_t return_single, uint32_t restart_scan,
                                           const NT_DIR_NAME *name)
{
    const char *expr;
    char shim_expr[NT_DIR_EXPR_MAX + 1];
    int first_query = 1;
    uint64_t offset = 0;
    uint64_t last_entry_end = 0;   /* actual end of the last entry (no trailing pad) */
    uint32_t entries_written = 0;
    uint8_t *prev_entry = (uint8_t *)0;
    /* Each entry is copied out of the filesystem once and matched and packed
     * from this copy, so another enumeration of the volume cannot change it
     * between the two. */
    struct vfs_dirent ent;
    struct vfs_dirent *de = &ent;
    int dir_error = 0;
    int no_fit = 0;     /* the loop stopped at an entry the buffer cannot hold */

    *info_out = 0;

    /* The FileName of the handle's first query filters every later one,
     * restarts included; a later call's is captured, never converted or kept.
     * With no handle there is nothing to keep it on, so each call's own
     * applies. */
    {
        NTSTATUS es = STATUS_SUCCESS;
        if (fo) {
            es = nt_dir_search_expr(fo, name, &expr, &first_query);
        } else {
            es = nt_dir_name_expr(name, shim_expr);
            expr = shim_expr;
            first_query = 0;   /* the legacy no-handle form keeps NO_MORE_FILES */
        }
        if (!NT_SUCCESS(es)) {
            return es;
        }
    }

    /* Handle RestartScan */
    if (restart_scan && fo)
        fo->dir_enum_index = 0;

    /* Get starting index */
    {
        uint32_t start_index = fo ? fo->dir_enum_index : 0;
        uint32_t min_record;
#ifdef KERNEL_TESTS
        {
            void (*pause)(void) = __atomic_load_n(&s_dir_query_test_pause, __ATOMIC_ACQUIRE);
            if (pause)
                pause();
        }
#endif

        /* Legacy info class 0: filename-only ASCII (original S6 behavior) */
        if (info_class == 0) {
            int got = vfs_readdir_entry(dir_node, start_index, de);
            while (got == VFS_DIR_ENTRY && !nt_name_in_expression(expr, de->name))
                got = vfs_readdir_entry(dir_node, ++start_index, de);
            if (got == VFS_DIR_ERROR) {
                if (fo) fo->dir_enum_index = start_index;
                return STATUS_IO_DEVICE_ERROR;
            }
            if (got != VFS_DIR_ENTRY) {
                NTSTATUS none = first_query ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
                if (fo) fo->dir_enum_index = start_index;
                return none;
            }
            {
                uint64_t i;
                for (i = 0; i < buf_size - 1 && de->name[i]; i++)
                    buf[i] = (uint8_t)de->name[i];
                buf[i] = '\0';
                if (fo) fo->dir_enum_index = start_index + 1;
                *info_out = i;
            }
            return STATUS_SUCCESS;
        }

        /* Extended info classes: pack entries into the output buffer. A
         * batch ends once the space left cannot hold the smallest record a
         * matching name needs. */
        min_record = dirq_min_record(info_class, dirq_expr_min_chars(expr));
        while (1) {
            struct vfs_stat st;
            struct vfs_node *child;
            uint32_t name_bytes, entry_size, aligned_size;
            uint32_t name_len, j;
            int got = vfs_readdir_entry(dir_node, start_index, de);

            if (got == VFS_DIR_ERROR) {
                dir_error = 1;
                break;
            }
            if (got != VFS_DIR_ENTRY)
                break;
            if (!nt_name_in_expression(expr, de->name)) {
                start_index++;
                continue;
            }

            /* The entry's metadata: the filesystem's own, read with the entry,
             * else through finddir and stat. A lookup or stat that fails is a
             * read failure like a failed entry read: the batch stops before
             * this entry, which is not consumed, so it is listed or reported
             * by the next call, never packed with made-up sizes. */
            st.size = 0; st.type = de->type; st.ctime = 0; st.mtime = 0; st.atime = 0; st.blocks = 0;
            if (de->has_stat) {
                st = de->st;
            } else {
                child = vfs_finddir(dir_node, de->name);
                if (!child ||
                    (child->ops && child->ops->stat && child->ops->stat(child, &st) != 0)) {
                    dir_error = 1;
                    break;
                }
                if (!child->ops || !child->ops->stat)
                    st.size = child->size;
            }

            /* Compute filename length in bytes (UTF-16). Capped at 255, the
             * Windows max path-component length; a disk-sourced name longer
             * than that is intentionally truncated to the component limit. */
            for (name_len = 0; name_len < 255 && de->name[name_len]; name_len++)
                ;
            name_bytes = name_len * 2;

            /* Compute entry size based on info class */
            switch (info_class) {
            case FileDirectoryInformation:
                entry_size = FILE_DIR_INFO_FIXED_SIZE + name_bytes;
                break;
            case FileBothDirectoryInformation:
                entry_size = FILE_BOTH_DIR_INFO_FIXED_SIZE + name_bytes;
                break;
            case FileIdBothDirectoryInformation:
                entry_size = FILE_ID_BOTH_DIR_INFO_FIXED_SIZE + name_bytes;
                break;
            default:
                return STATUS_INVALID_INFO_CLASS;
            }

            /* 8-byte align */
            aligned_size = (entry_size + 7) & ~(uint32_t)7;

            /* The ENTRY itself must fit; its trailing 8-byte pad is only needed
             * when another entry follows (the last entry keeps NextEntryOffset
             * 0 and no pad). Checking aligned_size here would wrongly reject an
             * exact-size single-entry / ReturnSingleEntry buffer. */
            if (offset + entry_size > buf_size) {
                no_fit = 1;
                break;
            }

            /* Fill the entry */
            {
                uint8_t *dst = buf + offset;
                FILETIME ct = dirq_vfs_to_filetime(st.ctime);
                FILETIME at = dirq_vfs_to_filetime(st.atime);
                FILETIME wt = dirq_vfs_to_filetime(st.mtime);
                uint64_t eof = st.size;
                uint64_t alloc = (eof + 4095) & ~(uint64_t)4095;
                uint32_t attrs = (st.type == VFS_DIRECTORY)
                    ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;

                /* Zero the entry region. aligned_size <= remaining by the
                 * space check above; clamp defensively, then memset. */
                {
                    uint32_t clear = aligned_size;
                    if (offset + clear > buf_size)
                        clear = (uint32_t)(buf_size - offset);
                    memset(dst, 0, clear);
                }

                if (info_class == FileDirectoryInformation) {
                    FILE_DIRECTORY_INFORMATION *di = (FILE_DIRECTORY_INFORMATION *)dst;
                    di->NextEntryOffset = 0;  /* updated below if more entries */
                    di->FileIndex = start_index;
                    di->CreationTime = ct;
                    di->LastAccessTime = at;
                    di->LastWriteTime = wt;
                    di->ChangeTime = wt;
                    di->EndOfFile = eof;
                    di->AllocationSize = alloc;
                    di->FileAttributes = attrs;
                    di->FileNameLength = name_bytes;
                    for (j = 0; j < name_len; j++)
                        di->FileName[j] = (uint16_t)(uint8_t)de->name[j];
                } else if (info_class == FileBothDirectoryInformation) {
                    FILE_BOTH_DIR_INFORMATION *bi = (FILE_BOTH_DIR_INFORMATION *)dst;
                    bi->NextEntryOffset = 0;
                    bi->FileIndex = start_index;
                    bi->CreationTime = ct;
                    bi->LastAccessTime = at;
                    bi->LastWriteTime = wt;
                    bi->ChangeTime = wt;
                    bi->EndOfFile = eof;
                    bi->AllocationSize = alloc;
                    bi->FileAttributes = attrs;
                    bi->FileNameLength = name_bytes;
                    bi->EaSize = 0;
                    bi->ShortNameLength = (uint8_t)dirq_make_short_name(de->name, bi->ShortName);
                    for (j = 0; j < name_len; j++)
                        bi->FileName[j] = (uint16_t)(uint8_t)de->name[j];
                } else {
                    FILE_ID_BOTH_DIR_INFORMATION *ii = (FILE_ID_BOTH_DIR_INFORMATION *)dst;
                    ii->NextEntryOffset = 0;
                    ii->FileIndex = start_index;
                    ii->CreationTime = ct;
                    ii->LastAccessTime = at;
                    ii->LastWriteTime = wt;
                    ii->ChangeTime = wt;
                    ii->EndOfFile = eof;
                    ii->AllocationSize = alloc;
                    ii->FileAttributes = attrs;
                    ii->FileNameLength = name_bytes;
                    ii->EaSize = 0;
                    ii->ShortNameLength = (uint8_t)dirq_make_short_name(de->name, ii->ShortName);
                    ii->FileId = (uint64_t)de->inode;
                    for (j = 0; j < name_len; j++)
                        ii->FileName[j] = (uint16_t)(uint8_t)de->name[j];
                }

                /* Link previous entry's NextEntryOffset */
                if (prev_entry) {
                    uint32_t *prev_neo = (uint32_t *)prev_entry;
                    *prev_neo = (uint32_t)(dst - prev_entry);
                }

                prev_entry = dst;
                last_entry_end = offset + entry_size;  /* unpadded end of this (so far last) entry */
                offset += aligned_size;
                entries_written++;
                start_index++;
            }

            if (return_single)
                break;
            /* A buffer that cannot hold another record ends the batch here,
             * before the next entry is read and matched. */
            if ((uint64_t)offset + min_record > buf_size)
                break;
        }

        /* Update cursor */
        if (fo)
            fo->dir_enum_index = start_index;
    }

    /* A batch that a read failure stopped after some entries returns them;
     * the cursor stays on the entry that failed, so the next call reads it
     * again and reports the failure if it persists (as NT returns the
     * entries that fit and leaves the rest to the next call). */
    if (entries_written == 0) {
        /* The loop's own stop says which: a read failure, an entry the
         * buffer cannot hold, or the end of the directory. */
        if (dir_error)
            return STATUS_IO_DEVICE_ERROR;
        if (no_fit)
            return STATUS_BUFFER_OVERFLOW;
        /* A handle's first query that finds nothing says there is no such
         * file; once something has been listed, the end is no more files. */
        return first_query ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
    }

    *info_out = last_entry_end;  /* actual bytes; last entry has no trailing pad */
    return STATUS_SUCCESS;
}
#ifdef KERNEL_TESTS
uint64_t nt_dir_query_cap_test(uint32_t info_class, uint32_t single)
{
    return nt_dir_query_cap(info_class, single);
}

/* The listing of a directory node through a file object the test made, under
 * the handle's query lock, so a fixture directory can fail an entry read or a
 * lookup on demand. */
NTSTATUS nt_dir_query_test(FILE_OBJECT *fo, struct vfs_node *dir, uint8_t *buf, uint64_t len,
                           uint64_t *info, uint32_t info_class, int single)
{
    NT_DIR_NAME none;
    mutex_t *m = nt_dir_query_lock_for(fo);
    NTSTATUS st;

    none.bytes = 0;
    none.defer = STATUS_SUCCESS;
    none.present = 0;
    mutex_lock(m);
    st = nt_query_directory_entries(fo, dir, buf, len, info, info_class, (uint32_t)single, 0, &none);
    mutex_unlock(m);
    return st;
}
#endif

static NTSTATUS nt_query_directory_file(HANDLE fh, IO_STATUS_BLOCK *iosb,
                                        uint8_t *buf, uint64_t buf_size,
                                        uint32_t info_class, uint32_t return_single,
                                        uint32_t restart_scan, const NT_DIR_NAME *name)
{
    struct vfs_node *dir_node;
    FILE_OBJECT *fo;
    mutex_t *m = (mutex_t *)0;
    uint32_t before = 0;
    NTSTATUS st;
    uint8_t *kb;
    uint32_t kn;
    uint64_t info = 0;

    /* The output buffer, the status block and the FileName were proved and
     * captured before the call took its Event (nt_dir_prepare). The entries
     * are packed in a kernel buffer and copied out by previous mode once the
     * query lock is released. Every error exit below sets iosb {status, 0}. */

    /* Validate the info class up front (not inside the loop): an invalid class
     * on an empty directory must return STATUS_INVALID_INFO_CLASS -- not
     * STATUS_NO_MORE_FILES. */
    if (info_class != 0 &&
        info_class != FileDirectoryInformation &&
        info_class != FileBothDirectoryInformation &&
        info_class != FileIdBothDirectoryInformation) {
        nt_iosb(iosb, STATUS_INVALID_INFO_CLASS, 0);
        return STATUS_INVALID_INFO_CLASS;
    }

    /* Resolve directory handle -> FILE_OBJECT -> vfs_node. Any nonzero handle
     * (INCLUDING the INVALID_HANDLE_VALUE sentinel (HANDLE)-1) MUST resolve to
     * a live File object; an invalid/closed/wrong-type handle returns
     * STATUS_INVALID_HANDLE (never silent C:\ enumeration), and a File object
     * whose node is not a directory returns STATUS_NOT_A_DIRECTORY. Only the
     * explicit no-handle value fh==0 uses the C:\ root legacy shim. */
    fo = (FILE_OBJECT *)0;
    if (fh != 0) {
        HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(
            &task_current()->handle_table, fh);
        OBJECT_HEADER *hdr;
        if (!entry || !entry->object) {
            nt_iosb(iosb, STATUS_INVALID_HANDLE, 0);
            return STATUS_INVALID_HANDLE;
        }
        hdr = OB_HEADER_FROM_BODY(entry->object);
        if (hdr->type != ObpFileType) {
            nt_iosb(iosb, STATUS_INVALID_HANDLE, 0);
            return STATUS_INVALID_HANDLE;
        }
        fo = (FILE_OBJECT *)entry->object;
        /* VFS type is a bit flag: a mounted drive root is VFS_DIRECTORY |
         * VFS_MOUNTPOINT, so test the DIRECTORY bit, not exact equality
         * (== would wrongly reject a real C:\ handle as not-a-directory). */
        if (!fo->vfs_node || !(fo->vfs_node->type & VFS_DIRECTORY)) {
            nt_iosb(iosb, STATUS_NOT_A_DIRECTORY, 0);
            return STATUS_NOT_A_DIRECTORY;
        }
        /* Gate enumeration on list/read access, like NtReadFile gates reads on
         * VFS_O_READ. A directory handle opened write-only (GENERIC_WRITE with
         * no read) must not enumerate. Normal opens (GENERIC_READ /
         * FILE_LIST_DIRECTORY / default) set VFS_O_READ via disposition_to_vfs,
         * so this passes for legitimate enumeration. Inside the fh!=0 branch, so
         * fo is non-NULL (the fh==0 shim has no FILE_OBJECT). */
        if (!ob_file_handle_may(entry, VFS_O_READ)) {
            nt_iosb(iosb, STATUS_ACCESS_DENIED, 0);
            return STATUS_ACCESS_DENIED;
        }
        dir_node = fo->vfs_node;
    } else {
        /* Explicit no-handle legacy shape: C:\ root. This implicit open bypasses
         * NtCreateFile's unveil check, so gate the root enumeration on unveil 'r'
         * (a task unveiled to a child subtree must not enumerate the root). */
        if (pledge_user_mode() &&
            unveil_check(task_current(), "C:\\", UNVEIL_R) != STATUS_SUCCESS) {
            nt_iosb(iosb, STATUS_ACCESS_DENIED, 0);
            return STATUS_ACCESS_DENIED;
        }
        dir_node = vfs_get_drive_root('C');
        if (!dir_node) {
            nt_iosb(iosb, STATUS_OBJECT_PATH_NOT_FOUND, 0);
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
    }

    /* One query of a handle at a time: its search expression, its restart and
     * its cursor are read and moved as one step, so two queries through one
     * handle (or two duplicates of it) never return the same entry. The
     * no-handle form has no cursor to share. The entries are packed in a
     * kernel buffer and copied to the caller under the same lock: a copy that
     * fails puts the cursor back, so a retry lists the entries it lost. */
    /* One record (the legacy class's NUL-terminated name, or a single entry)
     * needs no more than the largest record a 255-character name makes. */
    kb = nt_io_buf_get(buf_size < nt_dir_query_cap(info_class, return_single)
                       ? buf_size : nt_dir_query_cap(info_class, return_single), &kn);
    if (!kb) {
        nt_iosb(iosb, STATUS_INSUFFICIENT_RESOURCES, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (fo) {
        m = nt_dir_query_lock_for(fo);
        mutex_lock(m);
        before = fo->dir_enum_index;
    }
    st = nt_query_directory_entries(fo, dir_node, kb, kn, &info, info_class,
                                    return_single, restart_scan, name);
    if (NT_SUCCESS(st)) {
        /* The legacy class 0 hands back a NUL-terminated name. */
        NTSTATUS put;
#ifdef KERNEL_TESTS
        if (__atomic_exchange_n(&s_dir_query_test_fail_put, 0, __ATOMIC_ACQ_REL))
            put = STATUS_ACCESS_VIOLATION;
        else
#endif
            put = nt_put(buf, kb, info_class == 0 ? info + 1 : info);
        if (!NT_SUCCESS(put)) {
            st = put;
            info = 0;
            if (fo)
                fo->dir_enum_index = before;
        }
    }
    if (m)
        mutex_unlock(m);
    nt_io_buf_put(kb, kn);
    nt_iosb(iosb, st, NT_SUCCESS(st) ? info : 0);
    return st;
}

/* NtQueryDirectoryFile(FileHandle, Event, ApcRoutine, ApcContext,
 *     IoStatusBlock, FileInformation, Length, FileInformationClass,
 *     ReturnSingleEntry, FileName*, RestartScan): SSDT 0x0017. */
/* What a directory query needs of its caller, proved before it takes its
 * Event, as for a read or write (nt_io_prepare): a buffer, a status block it
 * can write, an output buffer it can write, and its FileName captured. */
static NTSTATUS nt_dir_prepare(uint64_t iosb, uint64_t buf, uint32_t len, uint64_t name, NT_DIR_NAME *captured)
{
    NTSTATUS st;

    if (!buf || len == 0)
        return STATUS_INVALID_PARAMETER;
    if (!iosb)
        return STATUS_ACCESS_VIOLATION;
    st = ProbeForWriteIfUser((void *)(uintptr_t)iosb, sizeof(IO_STATUS_BLOCK), 4);
    if (NT_SUCCESS(st))
        st = ProbeForWriteIfUser((void *)(uintptr_t)buf, len, 1);
    if (NT_SUCCESS(st))
        st = nt_dir_name_capture(name, captured);
    return st;
}

static NTSTATUS NtQueryDirectoryFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5, uint64_t a6,
                                             uint64_t a7, uint64_t a8, uint64_t a9,
                                             uint64_t a10, uint64_t a11)
{
    NT_IO_COMPLETION done;
    NT_DIR_NAME captured;
    NTSTATUS st;

    (void)a4;
    st = nt_dir_prepare(a5, a6, (uint32_t)a7, a10, &captured);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_io_completion_begin(a2, a3, &done);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_query_directory_file((HANDLE)(int32_t)a1, (IO_STATUS_BLOCK *)a5,
                                 (uint8_t *)a6, (uint32_t)a7, (uint32_t)a8,
                                 (uint8_t)a9 != 0, (uint8_t)a11 != 0, &captured);
    nt_io_completion_end(&done);
    return st;
}

/* ---- SystemInformationClass constants ----------------------------------- */
#define SystemBasicInformation              0
#define SystemProcessorInformation          1
#define SystemPerformanceInformation        2
#define SystemTimeOfDayInformation          3
#define SystemProcessInformation            5
#define SystemProcessorPerformanceInfo      8
#define SystemModuleInformation             11
#define SystemHandleInformation             16
#define SystemObjectInformation             17
#define SystemInterruptInformation          23
#define SystemExceptionInformation          33
#define SystemRegistryQuotaInformation      37
#define SystemFirmwareTableInformation      76    /* GetSystemFirmwareTable / EnumSystemFirmwareTables */
/* SystemKernelConfigInformation (0x1000) is defined in nt/sysconfig_info.h. */

/* SYSTEM_FIRMWARE_TABLE_ACTION values per Win32 SDK winternl.h.  */
#define SystemFirmwareTable_Enumerate       0
#define SystemFirmwareTable_Get             1

/* SYSTEM_FIRMWARE_TABLE_PROVIDER values (4-byte LE-packed ASCII).
 * 'ACPI' = 0x49504341, 'FIRM' = 0x4D524946, 'RSMB' = 0x424D5352. */
#define FW_PROVIDER_ACPI                    0x49504341U
#define FW_PROVIDER_FIRM                    0x4D524946U
#define FW_PROVIDER_RSMB                    0x424D5352U

/* RSMB header per Microsoft "Raw SMBIOS firmware table provider" doc:
 * 4 bytes Used20CallingMethod | MajorVersion | MinorVersion | DmiRevision
 * + 4 bytes Length + raw SMBIOS table bytes. */
struct raw_smbios_data {
    uint8_t  used20_calling_method;
    uint8_t  smbios_major_version;
    uint8_t  smbios_minor_version;
    uint8_t  dmi_revision;
    uint32_t length;
    /* uint8_t smbios_table_data[]; */
} __attribute__((packed));

/* ---- NtQuerySystemInformation -------------------------------------------
 * SSDT 0x00D0 -- system-wide information queries.
 * a1 = info class, a2 = buffer, a3 = buffer size,
 * a4 = return length pointer.
 * ----------------------------------------------------------------------- */
/* SYSTEM_KERNEL_CONFIG_INFORMATION marshaller (Impossible OS extension): a
 * read-only summary of the immutable kernel_config_t snapshot plus the runtime
 * tunable / feature counts and the policy lock phase. Read-only -- no privilege
 * required. Non-static so the config syscall unit tests exercise the marshalling
 * directly (at CPL 0 the IfUser probes are no-ops and copy_to_user to a kernel
 * buffer works). The set path is owned by NtSetSystemInformation and gated on
 * the security reference monitor's SeSinglePrivilegeCheck + per-token lock. */
NTSTATUS nt_query_kernel_config_information(void *buffer, uint32_t buf_size,
                                            uint32_t *return_length)
{
    SYSTEM_KERNEL_CONFIG_INFORMATION info;
    const uint32_t need = (uint32_t)sizeof(info);

    const kernel_config_t *kc = kernel_config_get();
    if (!kc)
        return STATUS_UNSUCCESSFUL;   /* snapshot not published yet */

    /* Report the required size to a two-pass caller before the capacity check
     * (return_length is itself a user pointer). */
    if (return_length) {
        NTSTATUS pst = ProbeForWriteIfUser(return_length,
                                           (uint32_t)sizeof(uint32_t), 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        if (copy_to_user(return_length, &need, (uint32_t)sizeof(uint32_t)) != 0)
            return STATUS_ACCESS_VIOLATION;
    }
    if (!buffer || buf_size < need)
        return STATUS_INFO_LENGTH_MISMATCH;

    info.Version        = kc->version;
    info.Size           = kc->size;
    info.BootMode       = kc->boot_mode;
    info.SafeMode       = kc->safe_mode;
    info.SafeModeReason = kc->safe_mode_reason;
    info.DebugEnabled   = kc->debug_enabled;
    info.TestMode       = kc->test_mode;
    info.LockPhase      = (uint8_t)kernel_tunable_lock_phase_get();
    info.LockdownLevel  = (uint8_t)kernel_lockdown_level_get();
    info.Reserved[0]    = 0;
    info.BootReason      = kc->boot_reason;
    info.SelectionReason = kc->selection_reason;
    info.TunableCount    = kernel_tunable_count();
    info.FeatureCount    = kernel_feature_count();

    NTSTATUS pst = ProbeForWriteIfUser(buffer, need, 4);
    if (pst != STATUS_SUCCESS)
        return pst;
    if (copy_to_user(buffer, &info, need) != 0)
        return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

/* SYSTEM_NOTIFICATION_INFORMATION marshaller (Impossible OS extension 0x1002): a
 * read-only Kernel Notification Facility diagnostics snapshot -- live state /
 * subscriber counts + cumulative publish / coalesced / security-denial + trace
 * drop/skip counters + KNF init health. All source values are best-effort
 * relaxed-atomic tallies or the subsystem-readiness oracle, so no lock is held.
 * Non-static so the KNF diagnostics unit test exercises the marshalling directly. */
NTSTATUS nt_query_notification_information(void *buffer, uint32_t buf_size,
                                          uint32_t *return_length)
{
    SYSTEM_NOTIFICATION_INFORMATION info;
    const uint32_t need = (uint32_t)sizeof(info);

    if (return_length) {
        NTSTATUS pst = ProbeForWriteIfUser(return_length,
                                           (uint32_t)sizeof(uint32_t), 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        if (copy_to_user(return_length, &need, (uint32_t)sizeof(uint32_t)) != 0)
            return STATUS_ACCESS_VIOLATION;
    }
    if (!buffer || buf_size < need)
        return STATUS_INFO_LENGTH_MISMATCH;

    memset(&info, 0, sizeof(info));
    info.Version = SYSTEM_NOTIFICATION_INFORMATION_VERSION;
    info.Size    = (uint16_t)sizeof(info);
    /* Three distinct health states. apply_result records BOTH DEGRADED and FATAL
     * in the degraded bitmap, so the degraded bit alone cannot tell them apart --
     * READY (BOOT_OK/DEGRADED both set ready) is the discriminator. Not ready =>
     * fatal init (UNAVAILABLE); ready + degraded bit => partial (DEGRADED). */
    if (kernel_subsystem_ready(SUBSYS_KNF)) {
        info.Flags |= SYSTEM_NOTIFICATION_FLAG_READY;
        if (kernel_subsystem_is_degraded(SUBSYS_KNF))
            info.Flags |= SYSTEM_NOTIFICATION_FLAG_DEGRADED;
    } else {
        info.Flags |= SYSTEM_NOTIFICATION_FLAG_UNAVAILABLE;
    }
    info.LiveStateCount  = knf_diag_live_state_count();
    info.SubscriberCount = knf_diag_subscriber_count();
    info.PublishCount    = knf_diag_publish_count();
    info.CoalescedCount  = knf_diag_coalesced_count();
    info.SecurityDenials = knf_diag_security_denial_count();
    info.DropsAtDispatch = knf_trace_drops_at_dispatch_count();
    info.TraceGuardSkips = knf_trace_skips_guard_count();

    NTSTATUS pst = ProbeForWriteIfUser(buffer, need, 4);
    if (pst != STATUS_SUCCESS)
        return pst;
    if (copy_to_user(buffer, &info, need) != 0)
        return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

/* SYSTEM_RESOURCE_PRESSURE_INFORMATION marshaller (Impossible OS extension
 * 0x1003): a read-only PSI-shaped stall-telemetry snapshot -- per resource
 * domain, cumulative some/full stall time plus 10/60/300 s averages in permille,
 * each row carrying its own VALID flag.
 *
 * The VALID flag is why this class exists in this shape. All three stall seams
 * (scheduler, allocator, block I/O) are owned by other TODOs and unwired, so
 * every row reports VALID clear today. A reader must treat that as "not
 * measured" -- reporting the zeroed averages as "no pressure" would be a
 * fabrication, and it is exactly what a flagless PSI-style class forces a reader
 * to do. The snapshot source takes the aggregator lock per row and returns a
 * copy, so nothing is held while marshalling. Non-static so the stall telemetry
 * unit test exercises the marshalling directly. */
NTSTATUS nt_query_resource_pressure_information(void *buffer, uint32_t buf_size,
                                                uint32_t *return_length)
{
    SYSTEM_RESOURCE_PRESSURE_INFORMATION info;
    quota_stall_summary_t summary;
    const uint32_t need = (uint32_t)sizeof(info);

    if (return_length) {
        NTSTATUS pst = ProbeForWriteIfUser(return_length,
                                           (uint32_t)sizeof(uint32_t), 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        if (copy_to_user(return_length, &need, (uint32_t)sizeof(uint32_t)) != 0)
            return STATUS_ACCESS_VIOLATION;
    }
    if (!buffer || buf_size < need)
        return STATUS_INFO_LENGTH_MISMATCH;

    memset(&info, 0, sizeof(info));

    /* ONE coherent generation of the whole state. Reading the metadata and each
     * row through separate queries would let the 2 s aggregation land between
     * two of them, so user mode could receive a window count from after a fold
     * beside rows from before it -- a torn snapshot an unprivileged caller can
     * provoke just by querying in a loop. */
    if (quota_stall_snapshot_all(&summary) != 0)
        return STATUS_UNSUCCESSFUL;

    info.Version          = SYSTEM_RESOURCE_PRESSURE_INFORMATION_VERSION;
    info.Size             = (uint16_t)sizeof(info);
    info.DomainCount      = SYSTEM_RESOURCE_PRESSURE_DOMAIN_COUNT;
    info.DomainSize       = (uint32_t)sizeof(SYSTEM_RESOURCE_PRESSURE_DOMAIN);
    info.UpdateIntervalNs = QUOTA_STALL_UPDATE_NS;
    info.LastUpdateNs     = summary.last_update_ns;
    info.WindowsClosed    = summary.windows_closed;
    /* The composite reports QUOTA_PRESSURE_UNKNOWN when no stall domain has been
     * measured. That sentinel is kernel-internal and deliberately does NOT cross
     * this boundary: SystemLevel keeps its published 0..3 space and the honesty
     * moves to a flag, so a reader that predates the flag decodes exactly what it
     * always did instead of meeting a 255 it has no case for. */
    if (quota_pressure_level_measured((quota_pressure_level_t)summary.system_level)) {
        info.SystemLevel = (uint32_t)summary.system_level;
        info.Flags |= SYSTEM_RESOURCE_PRESSURE_FLAG_SYSTEM_LEVEL_VALID;
    } else {
        info.SystemLevel = 0;   /* nothing measured; the flag above says so */
    }
    if (info.WindowsClosed != 0)
        info.Flags |= SYSTEM_RESOURCE_PRESSURE_FLAG_ARMED;

    for (uint32_t d = 0; d < SYSTEM_RESOURCE_PRESSURE_DOMAIN_COUNT; d++) {
        SYSTEM_RESOURCE_PRESSURE_DOMAIN *row = &info.Domains[d];
        const quota_stall_snapshot_t s = summary.domain[d];

        row->Domain = d;

        if (s.valid)
            row->Flags |= SYSTEM_RESOURCE_PRESSURE_FLAG_VALID;
        if (s.instrumented)
            row->Flags |= SYSTEM_RESOURCE_PRESSURE_FLAG_INSTRUMENTED;
        if (s.full_undefined)
            row->Flags |= SYSTEM_RESOURCE_PRESSURE_FLAG_FULL_UNDEFINED;

        row->SomeTotalNs = s.some_total_ns;
        row->FullTotalNs = s.full_total_ns;
        row->SomeAvg10   = s.some_avg[QUOTA_STALL_AVG10];
        row->SomeAvg60   = s.some_avg[QUOTA_STALL_AVG60];
        row->SomeAvg300  = s.some_avg[QUOTA_STALL_AVG300];
        row->FullAvg10   = s.full_avg[QUOTA_STALL_AVG10];
        row->FullAvg60   = s.full_avg[QUOTA_STALL_AVG60];
        row->FullAvg300  = s.full_avg[QUOTA_STALL_AVG300];
        row->Level       = s.level;
    }

    NTSTATUS pst = ProbeForWriteIfUser(buffer, need, 4);
    if (pst != STATUS_SUCCESS)
        return pst;
    if (copy_to_user(buffer, &info, need) != 0)
        return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

/* SYSTEM_NLS_INFORMATION marshaller (Impossible OS extension 0x1001): a
 * read-only snapshot of the active code-page / locale / UI-language policy and
 * the NLS/collation version. All source values are published (boot-cached ACP/
 * OEMCP, atomic locale caches, immutable NLS version) so no lock is held.
 * Non-static so the NLS syscall unit tests exercise the marshalling directly. */
NTSTATUS nt_query_nls_information(void *buffer, uint32_t buf_size,
                                 uint32_t *return_length)
{
    SYSTEM_NLS_INFORMATION info;
    const uint32_t need = (uint32_t)sizeof(info);

    /* Report the required size to a two-pass caller before the capacity check. */
    if (return_length) {
        NTSTATUS pst = ProbeForWriteIfUser(return_length,
                                           (uint32_t)sizeof(uint32_t), 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        if (copy_to_user(return_length, &need, (uint32_t)sizeof(uint32_t)) != 0)
            return STATUS_ACCESS_VIOLATION;
    }
    if (!buffer || buf_size < need)
        return STATUS_INFO_LENGTH_MISMATCH;

    /* Probe the output buffer before snapshotting so an invalid-but-sized buffer
     * fails without doing the field reads. */
    NTSTATUS pst = ProbeForWriteIfUser(buffer, need, 4);
    if (pst != STATUS_SUCCESS)
        return pst;

    info.AnsiCodePage    = nls_cp_get_acp();
    info.OemCodePage     = nls_cp_get_oemcp();
    info.SystemLcid      = nls_locale_get_system();
    info.UserLcid        = nls_locale_get_user();
    info.NlsVersion      = nls_get_version();
    /* Lock-free active UI language; the SAME source the MUI-query handlers read,
     * so all the NLS query surfaces agree on the UI language (the locked
     * nt_locale store is the settable NtQueryDefaultUILanguage value, a
     * separate concept). */
    info.UiLangId        = nls_locale_get_ui_language();
    info.InstallUiLangId = nt_locale_get_install_ui_language();

    if (copy_to_user(buffer, &info, need) != 0)
        return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

/* SystemAttestationReportInformation marshaller (contract in
 * nt/attest_syscall_info.h). `allowed` is the access decision and `snap` the
 * published document (NULL when none), both supplied by the caller so the unit
 * tests drive every branch with real tokens and a fixture document. The
 * decision comes first: a refused caller learns nothing, not even the size. */
NTSTATUS nt_query_attestation_information_from(int allowed, const uint8_t *snap,
                                               uint32_t snap_len, void *buffer,
                                               uint32_t buf_size, uint32_t *return_length)
{
    if (!allowed)
        return STATUS_ACCESS_DENIED;
    if (!snap || snap_len == 0u)
        return STATUS_NOT_FOUND;
    if (return_length) {
        NTSTATUS pst = ProbeForWriteIfUser(return_length, (uint32_t)sizeof(uint32_t), 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        if (copy_to_user(return_length, &snap_len, (uint32_t)sizeof(uint32_t)) != 0)
            return STATUS_ACCESS_VIOLATION;
    }
    if (!buffer || buf_size < snap_len)
        return STATUS_INFO_LENGTH_MISMATCH;
    {
        NTSTATUS pst = ProbeForWriteIfUser(buffer, snap_len, 1);
        if (pst != STATUS_SUCCESS)
            return pst;
    }
    if (copy_to_user(buffer, snap, snap_len) != 0)
        return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

static NTSTATUS nt_query_attestation_information(void *buffer, uint32_t buf_size,
                                                 uint32_t *return_length)
{
    const uint8_t *snap = (const uint8_t *)0;
    uint32_t len = 0u;
    int allowed = SeSubjectIsMemberOf(SeBuiltinAdministratorsSid, ssdt_previous_mode());

    if (allowed && !tpm_attest_report_snapshot(&snap, &len))
        snap = (const uint8_t *)0;
    return nt_query_attestation_information_from(allowed, snap, len, buffer, buf_size,
                                                 return_length);
}

static NTSTATUS NtQuerySystemInformation(uint64_t a1, uint64_t a2, uint64_t a3,
                                         uint64_t a4)
{
    uint32_t info_class = (uint32_t)a1;
    void *buffer = (void *)a2;
    uint32_t buf_size = (uint32_t)a3;
    uint32_t *return_length = (uint32_t *)a4;

    switch (info_class) {
    case SystemBasicInformation: {
        /* SYSTEM_BASIC_INFORMATION: page size, processor count, address limits */
        struct {
            uint32_t Reserved;
            uint32_t TimerResolution;
            uint32_t PageSize;
            uint32_t NumberOfPhysicalPages;
            uint32_t LowestPhysicalPageNumber;
            uint32_t HighestPhysicalPageNumber;
            uint32_t AllocationGranularity;
            uint64_t MinimumUserModeAddress;
            uint64_t MaximumUserModeAddress;
            uint64_t ActiveProcessorsAffinityMask;
            uint8_t  NumberOfProcessors;
            uint8_t  _pad[7];
        } *info = buffer;

        if (!buffer || buf_size < 64)
            return STATUS_BUFFER_TOO_SMALL;

        info->Reserved = 0;
        info->TimerResolution = 10000;  /* 10ms default */
        info->PageSize = VMM_PAGE_SIZE;
        info->NumberOfPhysicalPages = (uint32_t)pmm_get_total_frames();
        info->LowestPhysicalPageNumber = 1;
        info->HighestPhysicalPageNumber = info->NumberOfPhysicalPages;
        info->AllocationGranularity = 0x10000;  /* 64 KB */
        info->MinimumUserModeAddress = 0x10000;
        info->MaximumUserModeAddress = 0x7FFFFFFEFFFF;
        /* ONE snapshot of the live online set drives BOTH fields (TODO-10 S21).
         * Two separate reads let a CPU park between them and return a mask
         * whose population disagrees with NumberOfProcessors. The mask is also
         * the real membership, not (1 << count) - 1: slots are sparse, so a
         * dense mask claims a parked low CPU is available and omits the live
         * high one that replaced it. */
        {
            uint32_t online = smp_online_mask();
            info->ActiveProcessorsAffinityMask = (uint64_t)online;
            info->NumberOfProcessors = (uint8_t)smp_mask_count(online);
        }
        {
            int pi;
            for (pi = 0; pi < 7; pi++) info->_pad[pi] = 0;
        }
        if (return_length) *return_length = 64;
        return STATUS_SUCCESS;
    }
    case SystemProcessorInformation: {
        /* SYSTEM_PROCESSOR_INFORMATION: architecture and level */
        struct {
            uint16_t ProcessorArchitecture;
            uint16_t ProcessorLevel;
            uint16_t ProcessorRevision;
            uint16_t MaximumProcessors;
            uint32_t ProcessorFeatureBits;
        } *info = buffer;

        if (!buffer || buf_size < 12)
            return STATUS_BUFFER_TOO_SMALL;

        info->ProcessorArchitecture = 9;  /* AMD64 */
        info->ProcessorLevel = 6;
        info->ProcessorRevision = 0;
        /* MAXIMUM, so the DISCOVERED slot count (TODO-10 S21) -- a live count
         * here would shrink when a CPU parks, and a maximum that falls is not
         * a maximum. */
        info->MaximumProcessors = (uint16_t)smp_cpu_present_count();
        info->ProcessorFeatureBits = 0;
        if (return_length) *return_length = 12;
        return STATUS_SUCCESS;
    }
    case SystemPerformanceInformation: {
        /* SYSTEM_PERFORMANCE_INFORMATION: memory stats */
        struct {
            uint64_t AvailablePages;
            uint64_t CommittedPages;
            uint64_t CommitLimit;
        } *info = buffer;

        /* System performance counters require SeSystemProfilePrivilege for a
         * UserMode caller (KernelMode is trusted). */
        if (!SeSinglePrivilegeCheck(&SeSystemProfilePrivilege, ssdt_previous_mode()))
            return STATUS_PRIVILEGE_NOT_HELD;

        if (!buffer || buf_size < 24)
            return STATUS_BUFFER_TOO_SMALL;

        info->AvailablePages = pmm_get_free_frames();
        info->CommittedPages = pmm_get_used_frames();
        info->CommitLimit = pmm_get_total_frames();
        if (return_length) *return_length = 24;
        return STATUS_SUCCESS;
    }
    case SystemTimeOfDayInformation: {
        /* Return uptime in seconds */
        uint64_t *out = (uint64_t *)buffer;
        if (!buffer || buf_size < sizeof(uint64_t))
            return STATUS_BUFFER_TOO_SMALL;
        *out = uptime();
        if (return_length)
            *return_length = (uint32_t)sizeof(uint64_t);
        return STATUS_SUCCESS;
    }
    case SystemProcessInformation: {
        /* Process list with PID, state, name */
        struct {
            uint32_t pid;
            uint32_t state;
            char     name[32];
        } *out = buffer;
        uint32_t count = task_count();
        uint32_t max = buf_size / 40;
        uint32_t i, j;

        if (!buffer)
            return STATUS_INVALID_PARAMETER;

        if (return_length)
            *return_length = count * 40;

        if (max == 0)
            return STATUS_BUFFER_TOO_SMALL;

        for (i = 0; i < count && i < max; i++) {
            struct task *t = task_get_by_pid(i);
            if (!t) {
                out[i].pid = i;
                out[i].state = 0xFF;
                out[i].name[0] = '\0';
                continue;
            }
            out[i].pid = t->pid;
            out[i].state = t->state;
            if (t->name) {
                for (j = 0; j < 31 && t->name[j]; j++)
                    out[i].name[j] = t->name[j];
                out[i].name[j] = '\0';
            } else {
                out[i].name[0] = '\0';
            }
        }
        return STATUS_SUCCESS;
    }
    case SystemFirmwareTableInformation: {
        /* SYSTEM_FIRMWARE_TABLE_INFORMATION (Win32 SDK winternl.h):
         *   ULONG ProviderSignature;       caller input ('ACPI'/'RSMB'/'FIRM')
         *   SYSTEM_FIRMWARE_TABLE_ACTION Action;  0=enumerate, 1=get
         *   ULONG TableID;                 caller input (signature for get)
         *   ULONG TableBufferLength;       in: capacity, out: bytes-needed
         *   UCHAR TableBuffer[ANYSIZE_ARRAY];
         *
         * User-mode callers MUST be probed; previous-mode-aware
         * copy_from_user / copy_to_user wrappers are mandatory for every
         * read/write across the buffer.  Existing nt_section.c is the
         * reference pattern.  Every length addition uses
         * __builtin_add_overflow so a hostile firmware-reported size
         * cannot wrap and bypass the capacity check.
         */
        struct fwti_hdr {
            uint32_t provider_signature;
            uint32_t action;
            uint32_t table_id;
            uint32_t table_buffer_length;
        } __attribute__((packed));
        const uint32_t fwti_hdr_size = (uint32_t)sizeof(struct fwti_hdr);

        if (!buffer || buf_size < fwti_hdr_size)
            return STATUS_BUFFER_TOO_SMALL;

        /* F1: probe + copy header into a kernel local. */
        NTSTATUS pst = ProbeForReadIfUser(buffer, buf_size, 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        struct fwti_hdr local;
        if (copy_from_user(&local, buffer, fwti_hdr_size) != 0)
            return STATUS_ACCESS_VIOLATION;

        uint32_t provider = local.provider_signature;
        uint32_t action   = local.action;
        uint32_t table_id = local.table_id;
        uint32_t out_cap  = local.table_buffer_length;

        if (out_cap > (buf_size - fwti_hdr_size))
            return STATUS_INFO_LENGTH_MISMATCH;
        uint8_t *out_buf = (uint8_t *)buffer + fwti_hdr_size;
        /* F1: probe the entire writable area we may touch (header
         * write-back + table buffer), so all subsequent copy_to_user
         * calls operate on a region we have already validated. */
        pst = ProbeForWriteIfUser(buffer, fwti_hdr_size + out_cap, 4);
        if (pst != STATUS_SUCCESS)
            return pst;
        /* F3 (round-2 re-adversarial 2026-04-29): return_length is
         * also a user pointer; probe it once here so each write below
         * goes through copy_to_user safely. NULL is a valid Windows
         * caller convention (caller does not need the returned size). */
        if (return_length) {
            pst = ProbeForWriteIfUser(return_length,
                                       (uint32_t)sizeof(uint32_t), 4);
            if (pst != STATUS_SUCCESS)
                return pst;
        }

        if (provider == FW_PROVIDER_ACPI) {
            if (action == SystemFirmwareTable_Enumerate) {
                uint32_t total = 0;
                if (!acpi_enumerate_signatures((uint32_t *)0, 0, &total))
                    return STATUS_NOT_FOUND;
                /* F2: total * sizeof(uint32_t) is bounded by
                 * ACPI_ROOT_ENTRY_MAX (1024) * 4 = 4096; cannot wrap. */
                uint32_t needed_bytes = total * (uint32_t)sizeof(uint32_t);
                /* Write the bytes-needed back to user before length check
                 * so two-pass callers see the right value. */
                if (copy_to_user(&((struct fwti_hdr *)buffer)->table_buffer_length,
                                  &needed_bytes, (uint32_t)sizeof(uint32_t)) != 0)
                    return STATUS_ACCESS_VIOLATION;
                uint32_t total_out;
                if (__builtin_add_overflow(fwti_hdr_size, needed_bytes,
                                            &total_out))
                    return STATUS_INVALID_PARAMETER;
                if (return_length) {
                    uint32_t _rl_tmp = (uint32_t)(total_out);
                    if (copy_to_user(return_length, &_rl_tmp,
                                      (uint32_t)sizeof(uint32_t)) != 0)
                        return STATUS_ACCESS_VIOLATION;
                }
                if (out_cap < needed_bytes)
                    return STATUS_BUFFER_TOO_SMALL;
                uint32_t fit = needed_bytes / (uint32_t)sizeof(uint32_t);
                /* F4 (round-2 re-adversarial 2026-04-29): zero-initialize
                 * the local sigs[] AND use the second-pass total to
                 * derive the actual byte count. If the firmware view
                 * changes between the count probe and the fill pass,
                 * we must NOT copy_to_user the residual stack bytes
                 * past the actual write count -- doing so leaks
                 * uninitialized kernel stack to user-mode. */
                #define FW_SIG_LOCAL_MAX 1024U
                uint32_t sigs[FW_SIG_LOCAL_MAX];
                uint32_t z;
                for (z = 0; z < FW_SIG_LOCAL_MAX; z++) sigs[z] = 0;
                if (fit > FW_SIG_LOCAL_MAX) fit = FW_SIG_LOCAL_MAX;
                uint32_t actual = 0;
                acpi_enumerate_signatures(sigs, fit, &actual);
                /* `actual` is the (possibly-changed) total found this
                 * pass; the bytes we may copy out are bounded by
                 * min(actual, fit). */
                uint32_t copy_count = (actual < fit) ? actual : fit;
                uint32_t copy_bytes = copy_count * (uint32_t)sizeof(uint32_t);
                #undef FW_SIG_LOCAL_MAX
                if (copy_count > 0 &&
                    copy_to_user(out_buf, sigs, copy_bytes) != 0)
                    return STATUS_ACCESS_VIOLATION;
                return STATUS_SUCCESS;
            } else if (action == SystemFirmwareTable_Get) {
                const uint8_t *tbl_addr = (const uint8_t *)0;
                uint32_t tbl_size = 0;
                if (!acpi_get_raw_table(table_id, &tbl_addr, &tbl_size))
                    return STATUS_NOT_FOUND;
                if (copy_to_user(&((struct fwti_hdr *)buffer)->table_buffer_length,
                                  &tbl_size, (uint32_t)sizeof(uint32_t)) != 0)
                    return STATUS_ACCESS_VIOLATION;
                uint32_t total_out;
                if (__builtin_add_overflow(fwti_hdr_size, tbl_size,
                                            &total_out))
                    return STATUS_INVALID_PARAMETER;
                if (return_length) {
                    uint32_t _rl_tmp = (uint32_t)(total_out);
                    if (copy_to_user(return_length, &_rl_tmp,
                                      (uint32_t)sizeof(uint32_t)) != 0)
                        return STATUS_ACCESS_VIOLATION;
                }
                if (out_cap < tbl_size)
                    return STATUS_BUFFER_TOO_SMALL;
                if (copy_to_user(out_buf, tbl_addr, tbl_size) != 0)
                    return STATUS_ACCESS_VIOLATION;
                return STATUS_SUCCESS;
            }
            return STATUS_INVALID_PARAMETER;
        }

        if (provider == FW_PROVIDER_RSMB) {
            const uint8_t *raw_addr = (const uint8_t *)0;
            uint32_t raw_size = 0;
            if (!smbios_get_raw_table(&raw_addr, &raw_size, (uint64_t *)0))
                return STATUS_NOT_FOUND;
            const struct smbios_system_info *si = smbios_get_info();
            uint32_t hdr_size = (uint32_t)sizeof(struct raw_smbios_data);
            /* F2: total = hdr_size + raw_size MUST be overflow-checked.
             * raw_size is firmware-sourced uint32; an adversarial value
             * near UINT32_MAX would wrap a plain add, letting the
             * downstream memcpy(raw_size) copy gigabytes despite the
             * tiny capacity check passing. */
            uint32_t total;
            if (__builtin_add_overflow(hdr_size, raw_size, &total))
                return STATUS_INVALID_PARAMETER;

            if (action == SystemFirmwareTable_Enumerate) {
                uint32_t needed = (uint32_t)sizeof(uint32_t);
                if (copy_to_user(&((struct fwti_hdr *)buffer)->table_buffer_length,
                                  &needed, (uint32_t)sizeof(uint32_t)) != 0)
                    return STATUS_ACCESS_VIOLATION;
                if (return_length) {
                    uint32_t _rl_tmp = (uint32_t)(fwti_hdr_size + needed);
                    if (copy_to_user(return_length, &_rl_tmp,
                                      (uint32_t)sizeof(uint32_t)) != 0)
                        return STATUS_ACCESS_VIOLATION;
                }
                if (out_cap < needed)
                    return STATUS_BUFFER_TOO_SMALL;
                uint32_t one_zero = 0;
                if (copy_to_user(out_buf, &one_zero, needed) != 0)
                    return STATUS_ACCESS_VIOLATION;
                return STATUS_SUCCESS;
            } else if (action == SystemFirmwareTable_Get) {
                if (copy_to_user(&((struct fwti_hdr *)buffer)->table_buffer_length,
                                  &total, (uint32_t)sizeof(uint32_t)) != 0)
                    return STATUS_ACCESS_VIOLATION;
                uint32_t total_out;
                if (__builtin_add_overflow(fwti_hdr_size, total, &total_out))
                    return STATUS_INVALID_PARAMETER;
                if (return_length) {
                    uint32_t _rl_tmp = (uint32_t)(total_out);
                    if (copy_to_user(return_length, &_rl_tmp,
                                      (uint32_t)sizeof(uint32_t)) != 0)
                        return STATUS_ACCESS_VIOLATION;
                }
                if (out_cap < total)
                    return STATUS_BUFFER_TOO_SMALL;
                struct raw_smbios_data rsd_local;
                rsd_local.used20_calling_method = 0;
                rsd_local.smbios_major_version = si ? si->smbios_major : 0;
                rsd_local.smbios_minor_version = si ? si->smbios_minor : 0;
                rsd_local.dmi_revision = 0;
                rsd_local.length = raw_size;
                if (copy_to_user(out_buf, &rsd_local, hdr_size) != 0)
                    return STATUS_ACCESS_VIOLATION;
                if (copy_to_user(out_buf + hdr_size, raw_addr, raw_size) != 0)
                    return STATUS_ACCESS_VIOLATION;
                return STATUS_SUCCESS;
            }
            return STATUS_INVALID_PARAMETER;
        }

        if (provider == FW_PROVIDER_FIRM) {
            /* Legacy BIOS shadow region (0xC0000-0xFFFFF). Impossible OS
             * is UEFI-only; the bootloader does not preserve the BIOS
             * shadow segment. Matches Linux's posture on UEFI-only
             * systems. SCOPE-GAP-ALLOWED: legacy provider intentionally
             * unsupported on a UEFI-only kernel. */
            return STATUS_NOT_FOUND;
        }

        return STATUS_INVALID_PARAMETER;
    }
    case SystemKernelConfigInformation:
        return nt_query_kernel_config_information(buffer, buf_size, return_length);
    case SystemNlsInformation:
        return nt_query_nls_information(buffer, buf_size, return_length);
    case SystemNotificationInformation:
        return nt_query_notification_information(buffer, buf_size, return_length);
    case SystemResourcePressureInformation:
        return nt_query_resource_pressure_information(buffer, buf_size, return_length);
    case SystemAttestationReportInformation:
        return nt_query_attestation_information(buffer, buf_size, return_length);
    default:
        /* SCOPE-GAP-ALLOWED: NT API contract default for unrecognized
         * SystemInformationClass values; Windows ntoskrnl returns the
         * same. Adding new classes is per-class work, not a stub gap. */
        return STATUS_NOT_IMPLEMENTED;
    }
}

/* ---- NtSetSystemInformation (0x00D1) ------------------------------------
 * a1 = SystemInformationClass, a2 = buffer, a3 = length.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtSetSystemInformation(uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a1; (void)a2; (void)a3;
    /* Privileged operation -- requires SeSystemtimePrivilege (TODO-11) */
    return STATUS_NOT_IMPLEMENTED;
}

/* ---- Shutdown action codes for NtShutdownSystem ------------------------ */
#define ShutdownReboot      0
#define ShutdownPowerOff    1

/* ---- NtShutdownSystem ---------------------------------------------------
 * SSDT 0x00D7 -- wraps SYS_REBOOT and SYS_SHUTDOWN.
 * a1 = action (ShutdownReboot / ShutdownPowerOff).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtShutdownSystem(uint64_t a1)
{
    uint32_t action = (uint32_t)a1;

    /* Shutting down / rebooting requires SeShutdownPrivilege (KernelMode/Zw is
     * trusted). NtReboot is the ShutdownReboot action of this same syscall. */
    if (!SeSinglePrivilegeCheck(&SeShutdownPrivilege, ssdt_previous_mode()))
        return STATUS_PRIVILEGE_NOT_HELD;

    switch (action) {
    case ShutdownReboot:
        klog(LOG_INFO, "nt", "NtShutdownSystem: reboot requested");
        acpi_reboot();
        return STATUS_SUCCESS;  /* acpi_reboot does not return */
    case ShutdownPowerOff:
        klog(LOG_INFO, "nt", "NtShutdownSystem: power off requested");
        acpi_shutdown();
        return STATUS_SUCCESS;  /* acpi_shutdown does not return */
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

/* ---- NtCreateNamedPipeFile ----------------------------------------------
 * SSDT 0x001B -- wraps SYS_PIPE.
 * a1 = HANDLE* out array [2] (read end, write end).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtCreateNamedPipeFile(uint64_t a1)
{
    HANDLE *user_handles = (HANDLE *)a1;
    HANDLE pipe_handles[2];
    int ret;

    if (!user_handles)
        return STATUS_INVALID_PARAMETER;

    ret = ob_create_pipe_handles(&task_current()->handle_table, pipe_handles);
    if (ret != 0)
        return STATUS_NO_MEMORY;

    user_handles[0] = pipe_handles[0];  /* read end */
    user_handles[1] = pipe_handles[1];  /* write end */
    return STATUS_SUCCESS;
}

/* ---- NtClose ------------------------------------------------------------
 * SSDT 0x0000 -- wraps SYS_CLOSEHANDLE.
 * a1 = HANDLE.
 * ----------------------------------------------------------------------- */
static NTSTATUS Nt_Close(uint64_t a1)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int ret;

    ret = NtClose(&task_current()->handle_table, handle);
    if (ret != 0)
        return STATUS_INVALID_HANDLE;
    return STATUS_SUCCESS;
}

/* ---- Registration ------------------------------------------------------- */

void nt_syscall_register_ssdt(void)
{
    /* File I/O */
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateFile, NtCreateFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenFile, NtOpenFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtReadFile, NtReadFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtWriteFile, NtWriteFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryDirectoryFile, NtQueryDirectoryFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateNamedPipeFile, NtCreateNamedPipeFile));

    /* Core object operations (NtWaitForSingleObject moved to nt_sync.c) */
    ssdt_register(SSDT_ENTRY(SSDT_NtClose, Nt_Close));

    /* Process and thread (NtTerminateProcess moved to nt_process.c) */
    ssdt_register(SSDT_ENTRY(SSDT_NtYieldExecution, NtYieldExecution));

    /* System information */
    ssdt_register(SSDT_ENTRY(SSDT_NtQuerySystemInformation, NtQuerySystemInformation));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetSystemInformation, NtSetSystemInformation));

    /* Shutdown */
    ssdt_register(SSDT_ENTRY(SSDT_NtShutdownSystem, NtShutdownSystem));

    /* File metadata, device control, I/O completion (S13) */
    nt_file_register_ssdt();

    klog(LOG_INFO, "nt", "NT syscall: 31 NtXxx handlers registered");
}
