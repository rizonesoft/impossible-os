/* ============================================================================
 * nt_file.c -- NtXxx file metadata, device control, and I/O completion
 *
 * Implements SSDT handlers for NtQueryInformationFile, NtSetInformationFile,
 * NtDeleteFile, NtDeviceIoControlFile, NtFsControlFile, NtFlushBuffersFile,
 * NtLockFile, NtUnlockFile, NtNotifyChangeDirectoryFile,
 * NtQueryVolumeInformationFile, NtQueryAttributesFile, NtCancelIoFile,
 * NtCancelIoFileEx, NtCreateIoCompletion, NtSetIoCompletion,
 * NtRemoveIoCompletion, NtCreateMailslotFile, NtReadFileScatter,
 * NtWriteFileGather.
 *
 * XREF: 02-kernel-core/TODO-12-native-api-ssdt.md S13
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/klog.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/nt_sync.h"   /* NT_IO_COMPLETION: the Event of a native I/O call */
#include "libc/string.h"           /* memcpy / memset */
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/handle_table.h"
#include "kernel/fs/vfs.h"
#include "kernel/sched/task.h"
#include "kernel/nt/pledge.h"
#include "kernel/nt/zw.h"           /* ssdt_previous_mode via pledge_user_mode */
#include "kernel/mm/heap.h"
#include "kernel/timer.h"

/* External OB types */
#include "kernel/ob/ob.h"

/* ---- Helpers ------------------------------------------------------------ */

/* Look up a file handle -> FILE_OBJECT, validating type. */
/* The file a handle names, and the rights that handle grants, from one lookup of
 * its slot. The two fields are read one after the other, not as one snapshot:
 * holding the slot while it is used is section 3 of 02-kernel-core/TODO-05. */
static FILE_OBJECT *file_from_handle_entry(HANDLE h, HANDLE_TABLE_ENTRY *seen)
{
    HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(
        &task_current()->handle_table, h);
    HANDLE_TABLE_ENTRY e;

    if (!entry)
        return (FILE_OBJECT *)0;
    e.object = __atomic_load_n(&entry->object, __ATOMIC_ACQUIRE);
    e.granted_access = entry->granted_access;
    if (!e.object)
        return (FILE_OBJECT *)0;

    OBJECT_HEADER *hdr = OB_HEADER_FROM_BODY(e.object);
    if (hdr->type != ObpFileType)
        return (FILE_OBJECT *)0;

    if (seen)
        *seen = e;
    return (FILE_OBJECT *)e.object;
}

static FILE_OBJECT *file_from_handle(HANDLE h)
{
    return file_from_handle_entry(h, (HANDLE_TABLE_ENTRY *)0);
}

/* Convert VFS seconds-since-boot to FILETIME (100-ns ticks since 1601).
 * Adds boot epoch offset: boot_epoch_filetime() returns the FILETIME of
 * system boot. If unavailable, returns a fixed 2026 epoch. */
static FILETIME vfs_seconds_to_filetime(uint32_t secs)
{
    /* Approximate: use 2026-01-01 00:00:00 UTC as epoch fallback */
    FILETIME base = 133800288000000000ULL;  /* 2026-01-01 in FILETIME */
    return base + (uint64_t)secs * FILETIME_TICKS_PER_SECOND;
}

/* Copy ASCII name to UTF-16LE buffer. Returns bytes written (not chars). */
static uint32_t ascii_to_utf16(const char *src, uint16_t *dst, uint32_t max_chars)
{
    uint32_t i;
    for (i = 0; i < max_chars && src[i]; i++)
        dst[i] = (uint16_t)(uint8_t)src[i];
    return i * 2;  /* byte count */
}

/* Narrow a counted UTF-16 name to an ASCII C string in out[cap], validating the
 * full counted-string contract and failing closed. Callers MUST pass values
 * ALREADY snapshotted from caller-owned memory into locals (len_bytes/max_bytes/
 * buf read once), so the validation is bound to the data used -- no TOCTOU
 * re-read of a mutable UNICODE_STRING between the check and the copy. Rejects:
 * odd len (not whole WCHARs), len past the declared capacity, over-long (> cap-1
 * chars), embedded NUL (would truncate the counted name into a SHORTER aliased C
 * string), and any non-ASCII code unit (a lossy fold would alias to an unrelated
 * path). Real UTF-16/code-page conversion at this boundary is deferred; this is
 * the fail-closed ASCII narrowing shared by the file-name syscalls. */
static NTSTATUS nt_wname_to_ascii(const uint16_t *buf, uint32_t len_bytes,
                                  uint32_t max_bytes, char *out, uint32_t cap,
                                  uint32_t *out_chars)
{
    uint32_t chars, i;
    if (!buf || cap == 0)
        return STATUS_INVALID_PARAMETER;
    if ((len_bytes & 1u) || len_bytes > max_bytes)
        return STATUS_OBJECT_NAME_INVALID;
    chars = len_bytes / 2u;
    if (chars + 1u > cap)
        return STATUS_NAME_TOO_LONG;
    for (i = 0; i < chars; i++) {
        uint16_t wc = buf[i];
        if (wc == 0u || wc > 0x7Fu)
            return STATUS_OBJECT_NAME_INVALID;
        out[i] = (char)wc;
    }
    out[chars] = '\0';
    if (out_chars)
        *out_chars = chars;
    return STATUS_SUCCESS;
}

/* The ASCII path a caller's OBJECT_ATTRIBUTES names. The attributes, the
 * UNICODE_STRING and the name's bytes are each copied in by previous mode
 * before they are read, so a user pointer is never dereferenced in place and
 * each field is read once. */
static NTSTATUS nt_file_oa_name(const OBJECT_ATTRIBUTES *uoa, char *out, uint32_t cap)
{
    OBJECT_ATTRIBUTES koa;
    UNICODE_STRING kus;
    uint16_t wname[260];
    NTSTATUS st;

    if (!uoa)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&koa, uoa, sizeof(koa));
    if (!NT_SUCCESS(st))
        return st;
    if (!koa.ObjectName)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&kus, koa.ObjectName, sizeof(kus));
    if (!NT_SUCCESS(st))
        return st;
    if (!kus.Buffer)
        return STATUS_INVALID_PARAMETER;
    if ((kus.Length & 1u) || kus.Length > kus.MaximumLength)
        return STATUS_OBJECT_NAME_INVALID;
    if (kus.Length > sizeof(wname) || (uint32_t)kus.Length / 2u + 1u > cap)
        return STATUS_NAME_TOO_LONG;
    st = nt_get(wname, kus.Buffer, kus.Length);
    if (!NT_SUCCESS(st))
        return st;
    return nt_wname_to_ascii(wname, kus.Length, kus.MaximumLength, out, cap, (uint32_t *)0);
}

/* ---- The FileName expression of NtQueryDirectoryFile ------------------- */

static char nt_upper_ascii(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

int nt_name_in_expression(const char *expr, const char *name)
{
    /* One row of reachable name positions per expression character: the
     * expression consumed so far can end at name position p when row[p] is set.
     * O(expression x name), no backtracking, whatever the run of stars. */
    uint8_t rows[2][NT_DIR_EXPR_MAX + 2];
    uint8_t *cur = rows[0], *nxt = rows[1];
    uint32_t n, p, q, last_dot, fill;
    int any;

    if (!expr || !name)
        return 0;
    if (expr[0] == '*' && expr[1] == '\0')
        return 1;
    for (n = 0; n <= NT_DIR_EXPR_MAX && name[n]; n++)
        ;
    if (n > NT_DIR_EXPR_MAX)
        return 0;
    /* Literals and '?' alone match one name position each: one pass, not a
     * row per character. */
    for (p = 0; expr[p]; p++)
        if (expr[p] == '*' || expr[p] == DOS_STAR || expr[p] == DOS_QM || expr[p] == DOS_DOT)
            break;
    if (!expr[p]) {
        if (p != n)
            return 0;
        for (p = 0; p < n; p++)
            if (expr[p] != '?' && nt_upper_ascii(name[p]) != expr[p])
                return 0;
        return 1;
    }
    last_dot = n;   /* none */
    for (p = 0; p < n; p++)
        if (name[p] == '.')
            last_dot = p;

    memset(cur, 0, n + 1);
    cur[0] = 1;
    for (; *expr; expr++) {
        char e = *expr;

        memset(nxt, 0, n + 1);
        any = 0;
        fill = 0;
        for (p = 0; p <= n; p++) {
            if (!cur[p])
                continue;
            if (e == '*') {
                for (q = p; q <= n; q++)
                    nxt[q] = 1;
                any = 1;
                break;  /* every later start is covered by this one */
            } else if (e == DOS_STAR) {
                /* The interval ends at the last dot, or at the name's end once
                 * past it; ends never fall as p rises, so filling from the
                 * first unfilled position sets each position once a row. */
                uint32_t end = (last_dot < n && last_dot >= p) ? last_dot : n;
                for (q = (p > fill) ? p : fill; q <= end; q++)
                    nxt[q] = 1;
                if (end + 1 > fill)
                    fill = end + 1;
                any = 1;
            } else if (e == DOS_QM) {
                if (p == n || name[p] == '.')
                    nxt[p] = 1;
                else
                    nxt[p + 1] = 1;
                any = 1;
            } else if (e == DOS_DOT) {
                if (p == n) {
                    nxt[p] = 1;
                    any = 1;
                } else if (name[p] == '.') {
                    nxt[p + 1] = 1;
                    any = 1;
                }
            } else if (p < n && (e == '?' || nt_upper_ascii(name[p]) == e)) {
                nxt[p + 1] = 1;
                any = 1;
            }
        }
        if (!any)
            return 0;
        {
            uint8_t *t = cur;
            cur = nxt;
            nxt = t;
        }
    }
    return cur[n];
}

NTSTATUS nt_dir_name_capture(uint64_t user_name, NT_DIR_NAME *n)
{
    UNICODE_STRING us;
    NTSTATUS st;

    n->bytes = 0;
    n->defer = STATUS_SUCCESS;
    n->present = 0;
    if (!user_name)
        return STATUS_SUCCESS;
    n->present = 1;
    /* One snapshot of the counted string, then of its characters. */
    st = nt_get(&us, (const void *)user_name, sizeof(us));
    if (!NT_SUCCESS(st))
        return st;
    if (us.Length == 0)
        return STATUS_SUCCESS;
    if (!us.Buffer)
        return STATUS_ACCESS_VIOLATION;
    if ((us.Length & 1) || us.Length > us.MaximumLength || us.Length > sizeof(n->wide)) {
        /* Malformed or too long to keep: rejected only by a query that would
         * use it, but its declared characters are still the caller's memory
         * to prove before the Event. */
        n->defer = (us.Length > sizeof(n->wide) && !(us.Length & 1) && us.Length <= us.MaximumLength)
                 ? STATUS_NAME_TOO_LONG : STATUS_OBJECT_NAME_INVALID;
        return ProbeForReadTouchIfUser(us.Buffer, us.Length, 1);
    }
    st = nt_get(n->wide, us.Buffer, us.Length);
    if (!NT_SUCCESS(st))
        return st;
    n->bytes = us.Length;
    return STATUS_SUCCESS;
}

NTSTATUS nt_dir_name_expr(const NT_DIR_NAME *n, char *out)
{
    uint32_t i;
    NTSTATUS st;

    if (!n || !n->present || (!n->bytes && n->defer == STATUS_SUCCESS)) {
        out[0] = '*';
        out[1] = '\0';
        return STATUS_SUCCESS;
    }
    /* A kept format error is always a failure: a success-class status here
     * would hand back an expression that was never written. */
    if (n->defer != STATUS_SUCCESS)
        return NT_SUCCESS(n->defer) ? STATUS_OBJECT_NAME_INVALID : n->defer;
    st = nt_wname_to_ascii(n->wide, n->bytes, n->bytes, out, NT_DIR_EXPR_MAX + 1, (uint32_t *)0);
    if (!NT_SUCCESS(st))
        return st;
    for (i = 0; out[i]; i++)
        out[i] = nt_upper_ascii(out[i]);
    return STATUS_SUCCESS;
}

NTSTATUS nt_dir_expr_from_user(uint64_t user_name, char *out)
{
    NT_DIR_NAME n;
    NTSTATUS st = nt_dir_name_capture(user_name, &n);

    return NT_SUCCESS(st) ? nt_dir_name_expr(&n, out) : st;
}

NTSTATUS nt_dir_search_expr(FILE_OBJECT *fo, const NT_DIR_NAME *name,
                            const char **expr, int *first)
{
    char captured[NT_DIR_EXPR_MAX + 1];
    char *mine, *seen;
    uint32_t len;
    NTSTATUS st;

    *first = 0;
    seen = __atomic_load_n(&fo->search_expr, __ATOMIC_ACQUIRE);
    if (seen) {
        *expr = seen;
        return STATUS_SUCCESS;
    }

    /* Only the query that sets the expression converts its FileName; a later
     * one's is not read past its capture. */
    st = nt_dir_name_expr(name, captured);
    if (!NT_SUCCESS(st))
        return st;
    for (len = 0; captured[len]; len++)
        ;
    mine = (char *)kmalloc(len + 1);
    if (!mine)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(mine, captured, len + 1);

    /* Two first queries racing on one handle: one expression is kept, and the
     * call that loses takes the winner's. */
    seen = (char *)0;
    if (__atomic_compare_exchange_n(&fo->search_expr, &seen, mine, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        *expr = mine;
        *first = 1;
    } else {
        kfree(mine);
        *expr = seen;
    }
    return STATUS_SUCCESS;
}

/* ---- NtQueryInformationFile --------------------------------------------- */

/* Fill st from the file's VFS node: its filesystem's stat op, or the raw
 * vfs_node fields when it has none. A stat op that fails (a device error, a
 * volume lock it could not take) fails the query: the node's fields are
 * what a writer may be changing, so they are no answer. Called only by the
 * metadata info classes and only AFTER their buffer-size check, so a
 * too-small or cheap query never pays the (possibly allocating, disk-reading)
 * stat cost. */
static NTSTATUS nt_file_fill_stat(FILE_OBJECT *fo, struct vfs_stat *st)
{
    if (fo->vfs_node->ops && fo->vfs_node->ops->stat)
        return fo->vfs_node->ops->stat(fo->vfs_node, st) == 0 ? STATUS_SUCCESS
                                                                : STATUS_IO_DEVICE_ERROR;
    st->size = fo->vfs_node->size;
    st->type = fo->vfs_node->type;
    st->ctime = 0;
    st->mtime = 0;
    st->atime = 0;
    st->blocks = 0;
    return STATUS_SUCCESS;
}

/* Hand a file query's record to its caller, then the status block. `n` bytes of
 * `record` are copied; `total` is what Information reports. */
static NTSTATUS nt_file_reply(IO_STATUS_BLOCK *iosb, void *info, const void *record,
                              uint32_t n, uint64_t total, NTSTATUS status)
{
    IO_STATUS_BLOCK io = { .Status = status, .Information = total };
    NTSTATUS st = n ? nt_put(info, record, n) : STATUS_SUCCESS;

    if (NT_SUCCESS(st) && iosb)
        st = nt_put(iosb, &io, sizeof(io));
    return NT_SUCCESS(st) ? status : st;
}

/* A call that changes something is not made if its caller could not be told of
 * it: the block is probed first. What became of it is what the call returns,
 * even if the block has gone meanwhile. */
/* Every file service needs its status block, as on NT, in either mode, and
 * proves it before any effect: a call that could not be told what it did is
 * refused untouched. */
static NTSTATUS nt_file_probe(IO_STATUS_BLOCK *iosb)
{
    return iosb ? ProbeForWriteIfUser(iosb, sizeof(*iosb), 4) : STATUS_ACCESS_VIOLATION;
}

static NTSTATUS nt_file_done(IO_STATUS_BLOCK *iosb, NTSTATUS status)
{
    (void)nt_file_reply(iosb, (void *)0, (void *)0, 0, 0, status);
    return status;
}

static NTSTATUS NtQueryInformationFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                               uint64_t a4, uint64_t a5)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    void *info = (void *)a3;
    uint32_t length = (uint32_t)a4;
    uint32_t info_class = (uint32_t)a5;
    FILE_OBJECT *fo;
    struct vfs_stat st;
    NTSTATUS ps = nt_file_probe(iosb);

    if (!NT_SUCCESS(ps))
        return ps;
    fo = file_from_handle(fh);
    if (!fo || !fo->vfs_node)
        return STATUS_INVALID_HANDLE;

    if (!info)
        return STATUS_INVALID_PARAMETER;

    /* stat is fetched lazily inside the metadata cases AFTER their buffer-size
     * check (nt_file_fill_stat) -- a cheap class, an invalid class, or a
     * too-small buffer must not pay the stat cost (on NTFS a stat allocates a
     * PMM frame and reads an MFT record, so an eager stat would let an
     * error/cheap-query loop force allocation + disk I/O: local DoS). */
    switch (info_class) {
    case FileBasicInformation: {
        FILE_BASIC_INFORMATION bi = {0};
        if (length < sizeof(bi))
            return STATUS_BUFFER_TOO_SMALL;
        ps = nt_file_fill_stat(fo, &st);
        if (!NT_SUCCESS(ps))
            return ps;
        bi.CreationTime = vfs_seconds_to_filetime(st.ctime);
        bi.LastAccessTime = vfs_seconds_to_filetime(st.atime);
        bi.LastWriteTime = vfs_seconds_to_filetime(st.mtime);
        bi.ChangeTime = vfs_seconds_to_filetime(st.mtime);
        bi.FileAttributes = (st.type == VFS_DIRECTORY)
            ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        return nt_file_reply(iosb, info, &bi, sizeof(bi), sizeof(bi), STATUS_SUCCESS);
    }
    case FileStandardInformation: {
        FILE_STANDARD_INFORMATION si = {0};
        if (length < sizeof(si))
            return STATUS_BUFFER_TOO_SMALL;
        ps = nt_file_fill_stat(fo, &st);
        if (!NT_SUCCESS(ps))
            return ps;
        si.AllocationSize = (st.size + 4095) & ~(uint64_t)4095;
        si.EndOfFile = st.size;
        si.NumberOfLinks = 1;
        si.DeletePending = fo->vfs_node->delete_on_close || fo->vfs_node->delete_disposition;
        si.Directory = (st.type == VFS_DIRECTORY) ? 1 : 0;
        return nt_file_reply(iosb, info, &si, sizeof(si), sizeof(si), STATUS_SUCCESS);
    }
    case FileNameInformation: {
        FILE_NAME_INFORMATION ni;
        uint32_t avail_chars, full_chars, copy_chars, full_bytes, copied;
        NTSTATUS status;
        if (length < sizeof(uint32_t))
            return STATUS_BUFFER_TOO_SMALL;
        /* Full required name length. Bound the scan to VFS_MAX_NAME so a
         * corrupted/unterminated node name cannot read past the fixed-size
         * name storage. */
        for (full_chars = 0;
             full_chars < VFS_MAX_NAME && fo->vfs_node->name[full_chars];
             full_chars++)
            ;
        full_bytes = full_chars * 2;
        /* Copy count is bounded by BOTH the caller buffer AND the scanned
         * name length -- the buffer cap alone would let ascii_to_utf16 read
         * past name[] on an unterminated node. */
        avail_chars = (length - sizeof(uint32_t)) / sizeof(uint16_t);
        if (avail_chars > 260) avail_chars = 260;
        copy_chars = (avail_chars < full_chars) ? avail_chars : full_chars;
        copied = ascii_to_utf16(fo->vfs_node->name, ni.FileName, copy_chars);
        /* Win11 ZwQueryInformationFile contract: FileNameLength is the FULL
         * required byte length even when the buffer only held part of it, so
         * a grow-and-retry caller learns the real size. On truncation report
         * STATUS_BUFFER_OVERFLOW, not SUCCESS. */
        ni.FileNameLength = full_bytes;
        status = (copied < full_bytes) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
        return nt_file_reply(iosb, info, &ni, (uint32_t)sizeof(uint32_t) + copied,
                             sizeof(uint32_t) + copied, status);
    }
    case FilePositionInformation: {
        FILE_POSITION_INFORMATION pi = {0};
        if (length < sizeof(pi))
            return STATUS_BUFFER_TOO_SMALL;
        mutex_lock(&fo->pos_lock);
        pi.CurrentByteOffset = fo->offset;
        mutex_unlock(&fo->pos_lock);
        return nt_file_reply(iosb, info, &pi, sizeof(pi), sizeof(pi), STATUS_SUCCESS);
    }
    case FileNetworkOpenInformation: {
        FILE_NETWORK_OPEN_INFORMATION noi = {0};
        if (length < sizeof(noi))
            return STATUS_BUFFER_TOO_SMALL;
        ps = nt_file_fill_stat(fo, &st);
        if (!NT_SUCCESS(ps))
            return ps;
        noi.CreationTime = vfs_seconds_to_filetime(st.ctime);
        noi.LastAccessTime = vfs_seconds_to_filetime(st.atime);
        noi.LastWriteTime = vfs_seconds_to_filetime(st.mtime);
        noi.ChangeTime = vfs_seconds_to_filetime(st.mtime);
        noi.AllocationSize = (st.size + 4095) & ~(uint64_t)4095;
        noi.EndOfFile = st.size;
        noi.FileAttributes = (st.type == VFS_DIRECTORY)
            ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        return nt_file_reply(iosb, info, &noi, sizeof(noi), sizeof(noi), STATUS_SUCCESS);
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}

/* ---- NtSetInformationFile ----------------------------------------------- */

/* Apply FileBasicInformation. A zero time or attribute field means "leave this
 * alone" in the NT contract; each zero time reaches the filesystem as NULL, which is
 * how set_times spells that. */
NTSTATUS nt_file_apply_basic_info(struct vfs_node *node, const FILE_BASIC_INFORMATION *bi)
{
    int times = bi->CreationTime || bi->LastWriteTime || bi->LastAccessTime;

    /* Neither is done when one of them cannot be. */
    if ((times && (!node->ops || !node->ops->set_times)) ||
        (bi->FileAttributes && (!node->ops || !node->ops->set_attr)))
        return STATUS_NOT_SUPPORTED;
    if (times) {
        filetime_t ct, mt, at;

        ct.seconds = (uint32_t)filetime_to_unix_seconds(bi->CreationTime);
        mt.seconds = (uint32_t)filetime_to_unix_seconds(bi->LastWriteTime);
        at.seconds = (uint32_t)filetime_to_unix_seconds(bi->LastAccessTime);
        if (node->ops->set_times(node,
                                 bi->CreationTime ? &ct : (filetime_t *)0,
                                 bi->LastWriteTime ? &mt : (filetime_t *)0,
                                 bi->LastAccessTime ? &at : (filetime_t *)0) != 0)
            return STATUS_UNSUCCESSFUL;
    }
    if (bi->FileAttributes && node->ops->set_attr(node, bi->FileAttributes) != 0)
        return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

static NTSTATUS nt_file_set_info(HANDLE fh, const void *info, uint32_t length, uint32_t info_class)
{
    FILE_OBJECT *fo;
    HANDLE_TABLE_ENTRY seen;
    struct vfs_node *node;
    NTSTATUS st;

    fo = file_from_handle_entry(fh, &seen);
    if (!fo || !fo->vfs_node)
        return STATUS_INVALID_HANDLE;

    if (!info)
        return STATUS_INVALID_PARAMETER;

    node = fo->vfs_node;

    /* Handle access boundary: a destructive info class must not be reachable
     * through a read-only (or access-reduced) handle regardless of process
     * pledge/unveil -- otherwise an inherited/duplicated read handle could
     * truncate, delete, or rename. Require the handle to hold write access. */
    switch (info_class) {
    case FileBasicInformation:
    case FileEndOfFileInformation:
    case FileAllocationInformation:
    case FileRenameInformation:
        if (!ob_file_handle_may(&seen, VFS_O_WRITE))
            return STATUS_ACCESS_DENIED;
        break;
    case FileDispositionInformation:
        /* Deleting takes the DELETE right, as on Windows: the open then
         * holds the delete reservation other handles' sharing can refuse. */
        if (!ob_file_handle_may(&seen, VFS_O_DELETE))
            return STATUS_ACCESS_DENIED;
        break;
    default:
        break;
    }

    /* Argument-dependent pledge check: rename/dispose require cpath,
     * truncate/allocate/set-attributes require wpath (the coarse dispatcher
     * classifies NtSetInformationFile as core because the category depends on
     * info_class). A violation returns and the dispatcher terminates. */
    if (pledge_user_mode()) {
        NTSTATUS pr = pledge_check_setinfo(task_current(), info_class);
        if (pr != STATUS_SUCCESS)
            return pr;
    }

    /* unveil: mutating an ALREADY-OPEN file still requires the appropriate
     * write/create permission on its path -- an r-only unveiled handle must not
     * truncate, delete, rename, or alter metadata. Reconstruct the source path
     * and check it fail-closed (rename also checks the destination in its case). */
    if (pledge_user_mode() &&
        __atomic_load_n(&task_current()->unveil_active, __ATOMIC_ACQUIRE)) {
        uint8_t need_u = 0;
        switch (info_class) {
        case FileBasicInformation:
        case FileEndOfFileInformation:
        case FileAllocationInformation:
            need_u = UNVEIL_W; break;
        case FileDispositionInformation:
        case FileRenameInformation:   /* removes the source name -> cpath on source */
            need_u = UNVEIL_C; break;
        default: break;
        }
        if (need_u) {
            /* fo->path is the authoritative canonical open path (node parent
             * chains are unreliable on IXFS/FAT32). Fail closed if absent (NULL
             * on a pipe / path-alloc failure) OR stale (a prior rename via this
             * handle -- the path no longer names the file, so it cannot be
             * authorized; the process must reopen at the new name to mutate). */
            if (fo->path_stale || !fo->path || fo->path[0] == '\0' ||
                unveil_check(task_current(), fo->path, need_u) != STATUS_SUCCESS)
                return STATUS_ACCESS_DENIED;
        }
    }

    switch (info_class) {
    case FileBasicInformation: {
        FILE_BASIC_INFORMATION bi;
        if (length < sizeof(FILE_BASIC_INFORMATION))
            return STATUS_BUFFER_TOO_SMALL;
        st = nt_get(&bi, info, sizeof(bi));
        if (!NT_SUCCESS(st))
            return st;
        return nt_file_apply_basic_info(node, &bi);
    }
    case FileDispositionInformation: {
        FILE_DISPOSITION_INFORMATION di;
        if (length < sizeof(FILE_DISPOSITION_INFORMATION))
            return STATUS_BUFFER_TOO_SMALL;
        st = nt_get(&di, info, sizeof(di));
        if (!NT_SUCCESS(st))
            return st;
        /* The disposition only: a committed delete-on-close open is not
         * this handle's to cancel. */
        node->delete_disposition = di.DeleteFile ? 1 : 0;
        return STATUS_SUCCESS;
    }
    case FilePositionInformation: {
        FILE_POSITION_INFORMATION pi;
        if (length < sizeof(FILE_POSITION_INFORMATION))
            return STATUS_BUFFER_TOO_SMALL;
        st = nt_get(&pi, info, sizeof(pi));
        if (!NT_SUCCESS(st))
            return st;
        mutex_lock(&fo->pos_lock);
        fo->offset = pi.CurrentByteOffset;
        mutex_unlock(&fo->pos_lock);
        return STATUS_SUCCESS;
    }
    case FileEndOfFileInformation: {
        FILE_END_OF_FILE_INFORMATION ei;
        if (length < sizeof(FILE_END_OF_FILE_INFORMATION))
            return STATUS_BUFFER_TOO_SMALL;
        st = nt_get(&ei, info, sizeof(ei));
        if (!NT_SUCCESS(st))
            return st;
        if (!node->ops || !node->ops->truncate)
            return STATUS_NOT_SUPPORTED;
        if (vfs_truncate_node(node, ei.EndOfFile) != 0)
            return STATUS_UNSUCCESSFUL;
        return STATUS_SUCCESS;
    }
    case FileRenameInformation: {
        FILE_RENAME_INFORMATION ri;
        char ascii_name[260];
        uint32_t fixed_size, fnl;
        NTSTATUS rns;
        /* Fixed header: ReplaceIfExists(1) + pad(7) + RootDirectory(8) + FileNameLength(4) = 20 */
        fixed_size = 20;
        if (length < fixed_size)
            return STATUS_BUFFER_TOO_SMALL;
        /* Snapshot the header ONCE (the info buffer is caller memory), reject
         * an empty name, and bound it against the info buffer with subtraction
         * (fixed_size + fnl can wrap; length >= fixed_size was checked above). */
        st = nt_get(&ri, info, fixed_size);
        if (!NT_SUCCESS(st))
            return st;
        if (ri.RootDirectory)
            return STATUS_NOT_SUPPORTED;   /* only within its own directory yet */
        fnl = ri.FileNameLength;
        if (fnl == 0)
            return STATUS_OBJECT_NAME_INVALID;
        if (fnl > length - fixed_size)
            return STATUS_BUFFER_TOO_SMALL;
        if (fnl & 1)
            return STATUS_OBJECT_NAME_INVALID;
        if (fnl > sizeof(ri.FileName))
            return STATUS_NAME_TOO_LONG;
        st = nt_get(ri.FileName, (const uint8_t *)info + fixed_size, fnl);
        if (!NT_SUCCESS(st))
            return st;
        /* Fail-closed narrow (odd length, embedded NUL, non-ASCII, over-long all
         * rejected before any rename) -- same helper as NtDeleteFile so a rename
         * target cannot lossily alias to an unrelated path. */
        rns = nt_wname_to_ascii(ri.FileName, fnl, fnl, ascii_name,
                                sizeof(ascii_name), (uint32_t *)0);
        if (rns != STATUS_SUCCESS)
            return rns;
        /* Unveil the DESTINATION, not just the (already-open) source: a rename
         * to a sibling name would otherwise escape a file-granularity unveil.
         * Rename is same-parent-dir, so dest = dirname(source) + '\' + newname. */
        if (pledge_user_mode() &&
            __atomic_load_n(&task_current()->unveil_active, __ATOMIC_ACQUIRE)) {
            const char *src_path = fo->path;   /* authoritative canonical path */
            char dst_path[VFS_MAX_PATH];
            uint32_t cut, j, k, namelen, plen;
            /* Fail CLOSED: without the source path the destination cannot be
             * verified against unveil -- deny (NULL on a path-alloc failure). */
            if (!src_path || src_path[0] == '\0')
                return STATUS_ACCESS_DENIED;
            for (plen = 0; src_path[plen]; plen++)
                ;
            cut = plen;
            while (cut > 0 && src_path[cut - 1] != '\\')
                cut--;                         /* strip the source's last component */
            for (namelen = 0; ascii_name[namelen]; namelen++)
                ;
            /* Deny on truncation: unveil must authorize the SAME complete path
             * the rename will use, not a silently shortened prefix. */
            if (cut + namelen >= VFS_MAX_PATH)
                return STATUS_ACCESS_DENIED;
            j = 0;
            for (k = 0; k < cut; k++)
                dst_path[j++] = src_path[k];
            for (k = 0; k < namelen; k++)
                dst_path[j++] = ascii_name[k];
            dst_path[j] = '\0';
            if (unveil_check(task_current(), dst_path, UNVEIL_C) != STATUS_SUCCESS)
                return STATUS_ACCESS_DENIED;
        }
        /* Rename must be supported by the FS; a node with no parent/rename op
         * cannot be renamed -- report the failure instead of a false success
         * that would also wrongly poison the handle's path below. */
        if (!node->parent || !node->parent->ops || !node->parent->ops->rename)
            return STATUS_NOT_SUPPORTED;
        /* An open file cannot take another's place yet: one in the way stays. The driver
         * renames the file that is open where it can: its name may open another. */
        if ((node->ops && node->ops->rename_open
                 ? node->ops->rename_open(node, ascii_name, 0)
                 : node->parent->ops->rename(node->parent, node->name, ascii_name, 0)) != 0)
            return ri.ReplaceIfExists ? STATUS_NOT_SUPPORTED : STATUS_UNSUCCESSFUL;
        /* fo->path is IMMUTABLE for this handle's life (allocated at open, freed
         * once at file_on_delete): mutating it here would reintroduce a cross-
         * handle UAF/double-free and a rename-OOM bypass. Instead, MARK the path
         * stale (only after a REAL rename) so a later same-handle path-mutating
         * setinfo fails closed under unveil (it would otherwise authorize against
         * the old name). Node-shared canonical-path tracking (which would let it
         * succeed correctly) is the filed TODO-12 s13 work. */
        fo->path_stale = 1;
        return STATUS_SUCCESS;
    }
    case FileAllocationInformation: {
        /* Space past the end cannot be reserved without moving the end; an
         * allocation shorter than the file does move it. */
        FILE_ALLOCATION_INFORMATION ai;
        if (length < sizeof(FILE_ALLOCATION_INFORMATION))
            return STATUS_BUFFER_TOO_SMALL;
        st = nt_get(&ai, info, sizeof(ai));
        if (!NT_SUCCESS(st))
            return st;
        if (ai.AllocationSize > node->size)
            return STATUS_NOT_SUPPORTED;
        if (ai.AllocationSize < node->size) {
            if (!node->ops || !node->ops->truncate)
                return STATUS_NOT_SUPPORTED;
            if (vfs_truncate_node(node, ai.AllocationSize) != 0)
                return STATUS_UNSUCCESSFUL;
        }
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}

static NTSTATUS NtSetInformationFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5)
{
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    NTSTATUS st = nt_file_probe(iosb);

    if (!NT_SUCCESS(st))
        return st;
    return nt_file_done(iosb, nt_file_set_info((HANDLE)(int32_t)a1, (const void *)a3, (uint32_t)a4, (uint32_t)a5));
}

/* ---- NtDeleteFile ------------------------------------------------------- */

static NTSTATUS NtDeleteFile_handler(uint64_t a1)
{
    /* a1 = OBJECT_ATTRIBUTES* (we extract the path) */
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a1;
    char path[260];
    char resolved[VFS_MAX_PATH];
    int ret;
    NTSTATUS ns;

    ns = nt_file_oa_name(oa, path, sizeof(path));
    if (ns != STATUS_SUCCESS)
        return ns;

    /* Resolve relative paths against the caller's cwd before the VFS call. */
    if (task_resolve_path(path, resolved, sizeof(resolved)) != 0)
        return STATUS_OBJECT_PATH_INVALID;

    /* Deleting a file is a cpath operation (pledge) and needs unveil 'c' on the
     * path. VFS_O_DELETE_ON_CLOSE maps to both. A pledge violation returns and
     * the dispatcher terminates; an unveil denial returns STATUS_ACCESS_DENIED. */
    if (pledge_user_mode()) {
        struct task *t = task_current();
        NTSTATUS pr = pledge_check_file(t, VFS_O_DELETE_ON_CLOSE);
        if (pr != STATUS_SUCCESS)
            return pr;
        pr = unveil_check(t, resolved, UNVEIL_C);
        if (pr != STATUS_SUCCESS)
            return pr;
    }

    ret = vfs_unlink(resolved);
    return (ret == 0) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

/* ---- NtFlushBuffersFile ------------------------------------------------- */

static NTSTATUS NtFlushBuffersFile_handler(uint64_t a1, uint64_t a2)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    FILE_OBJECT *fo;
    NTSTATUS ps = nt_file_probe(iosb);

    if (!NT_SUCCESS(ps))
        return ps;
    fo = file_from_handle(fh);
    if (!fo || !fo->vfs_node)
        return STATUS_INVALID_HANDLE;

    /* vfs_flush is the durability boundary (cache write-back + device
     * cache sync); a swallowed failure here would let FlushFileBuffers
     * acknowledge data the disk never accepted. */
    {
        NTSTATUS st = (vfs_flush(fo->vfs_node) == 0)
                      ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
        return nt_file_done(iosb, st);
    }
}

/* ---- NtLockFile / NtUnlockFile ------------------------------------------ */

/* A lock's range, read from the caller's two LARGE_INTEGERs. */
static NTSTATUS nt_lock_range(uint64_t offset_ptr, uint64_t length_ptr,
                              uint64_t *offset, uint64_t *length)
{
    NTSTATUS st;

    if (!offset_ptr || !length_ptr)
        return STATUS_ACCESS_VIOLATION;
    st = nt_get(offset, (const void *)offset_ptr, sizeof(*offset));
    if (NT_SUCCESS(st))
        st = nt_get(length, (const void *)length_ptr, sizeof(*length));
    if (!NT_SUCCESS(st))
        return st;
    /* Both are signed on Windows: a negative offset or length is refused. */
    if ((int64_t)*offset < 0 || (int64_t)*length < 0)
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

/* NtLockFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 *            ByteOffset*, Length*, Key, FailImmediately, ExclusiveLock).
 * The lock is owned by the calling process; ownership by the open and the key
 * is the VFS byte-range lock work, and waiting for a conflicting lock to go when
 * FailImmediately is FALSE is the NT service options work, so a conflict is refused
 * with STATUS_LOCK_NOT_GRANTED either way. */
static NTSTATUS NtLockFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6,
                                   uint64_t a7, uint64_t a8, uint64_t a9,
                                   uint64_t a10)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a5;
    int exclusive = (uint8_t)a10 != 0;
    NT_IO_COMPLETION done;
    uint64_t offset, length;
    FILE_OBJECT *fo;
    NTSTATUS st;
    int ret;

    (void)a4; /* ApcContext: no APC is accepted */
    (void)a8; /* Key */
    (void)a9; /* FailImmediately */

    /* Its status block is proved before the Event, as for a read or write. */
    st = nt_file_probe(iosb);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_lock_range(a6, a7, &offset, &length);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_io_completion_begin(a2, a3, &done);
    if (!NT_SUCCESS(st))
        return st;

    fo = file_from_handle(fh);
    if (!fo || !fo->vfs_node) {
        st = STATUS_INVALID_HANDLE;
    } else {
        ret = vfs_lock_file(fo->vfs_node, task_current()->pid,
                            offset, length, exclusive);
        st = ret == 0 ? STATUS_SUCCESS : STATUS_LOCK_NOT_GRANTED;
    }
    st = nt_file_done(iosb, st);
    nt_io_completion_end(&done);
    return st;
}

/* NtUnlockFile(FileHandle, IoStatusBlock, ByteOffset*, Length*, Key). */
static NTSTATUS NtUnlockFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                     uint64_t a4, uint64_t a5)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    uint64_t offset, length;
    FILE_OBJECT *fo;
    NTSTATUS st;

    (void)a5; /* Key: lock ownership by open and key is the VFS's */

    st = nt_file_probe(iosb);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_lock_range(a3, a4, &offset, &length);
    if (!NT_SUCCESS(st))
        return st;
    fo = file_from_handle(fh);
    if (!fo || !fo->vfs_node)
        return nt_file_done(iosb, STATUS_INVALID_HANDLE);
    if (vfs_unlock_file(fo->vfs_node, task_current()->pid, offset, length) != 0)
        return nt_file_done(iosb, STATUS_RANGE_NOT_LOCKED);
    return nt_file_done(iosb, STATUS_SUCCESS);
}

/* ---- NtDeviceIoControlFile ---------------------------------------------- */

static NTSTATUS NtDeviceIoControlFile_handler(void)
{
    /* a1=Handle, a2=Event, a3=ApcRoutine, a4=ApcContext,
     * a5=IoStatusBlock, a6 encodes IoControlCode.
     * For now: route to VFS ioctl if available. */

    /* Device I/O control requires the IRP framework which is not yet
     * implemented. Return STATUS_INVALID_DEVICE_REQUEST until IRP
     * dispatch is available (-> XREF: TODO-04 drivers). */
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- NtFsControlFile ---------------------------------------------------- */

static NTSTATUS NtFsControlFile_handler(void)
{
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- NtNotifyChangeDirectoryFile ---------------------------------------- */

static NTSTATUS NtNotifyChangeDirectoryFile_handler(void)
{
    /* Change notifications require async I/O completion (IRP pending).
     * Return STATUS_PENDING is incorrect without actual queuing.
     * Return STATUS_INVALID_DEVICE_REQUEST for now. */
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- NtQueryVolumeInformationFile --------------------------------------- */

static NTSTATUS NtQueryVolumeInformationFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                     uint64_t a4, uint64_t a5)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    void *buf = (void *)a3;
    uint32_t length = (uint32_t)a4;
    uint32_t fs_class = (uint32_t)a5;
    FILE_OBJECT *fo;
    NTSTATUS ps = nt_file_probe(iosb);

    if (!NT_SUCCESS(ps))
        return ps;
    fo = file_from_handle(fh);
    if (!fo || !fo->vfs_node)
        return STATUS_INVALID_HANDLE;

    if (!buf)
        return STATUS_INVALID_PARAMETER;

    switch (fs_class) {
    case FileFsSizeInformation: {
        FILE_FS_SIZE_INFORMATION si = {0};
        if (length < sizeof(si))
            return STATUS_BUFFER_TOO_SMALL;
        si.TotalAllocationUnits = 256 * 1024;  /* 1 GiB in 4K units */
        si.AvailableAllocationUnits = 128 * 1024;  /* 512 MiB free */
        si.SectorsPerAllocationUnit = 8;  /* 4K = 8 * 512 */
        si.BytesPerSector = 512;
        return nt_file_reply(iosb, buf, &si, sizeof(si), sizeof(si), STATUS_SUCCESS);
    }
    case FileFsVolumeInformation: {
        /* Fixed header ends at VolumeLabel; the label is a variable field. A
         * buffer that holds the header but not the whole label gets the header
         * and BUFFER_OVERFLOW with the required size. */
        FILE_FS_VOLUME_INFORMATION vi = {0};
        const uint32_t hdr =
            (uint32_t)__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
        const uint32_t label_bytes = 10 * 2;  /* "Impossible" in UTF-16 */
        int fits = length >= hdr + label_bytes;
        if (length < hdr)
            return STATUS_BUFFER_TOO_SMALL;
        vi.VolumeCreationTime = vfs_seconds_to_filetime(0);
        vi.VolumeSerialNumber = 0x494D5053;  /* "IMPS" */
        vi.SupportsObjects = 1;
        vi.VolumeLabelLength = label_bytes;
        (void)ascii_to_utf16("Impossible", vi.VolumeLabel, 32);
        return nt_file_reply(iosb, buf, &vi, fits ? hdr + label_bytes : hdr, hdr + label_bytes,
                             fits ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW);
    }
    case FileFsAttributeInformation: {
        FILE_FS_ATTRIBUTE_INFORMATION ai = {0};
        const uint32_t hdr =
            (uint32_t)__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
        const uint32_t name_bytes = 4 * 2;  /* "IXFS" in UTF-16 */
        int fits = length >= hdr + name_bytes;
        if (length < hdr)
            return STATUS_BUFFER_TOO_SMALL;
        ai.FileSystemAttributes = 0x00000003;  /* case sensitive + case preserved */
        ai.MaximumComponentNameLength = 255;
        ai.FileSystemNameLength = name_bytes;
        (void)ascii_to_utf16("IXFS", ai.FileSystemName, 16);
        return nt_file_reply(iosb, buf, &ai, fits ? hdr + name_bytes : hdr, hdr + name_bytes,
                             fits ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW);
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}

/* ---- NtQueryAttributesFile ---------------------------------------------- */

static NTSTATUS NtQueryAttributesFile_handler(uint64_t a1, uint64_t a2)
{
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a1;
    FILE_BASIC_INFORMATION *bi = (FILE_BASIC_INFORMATION *)a2;
    char path[260];
    char resolved[VFS_MAX_PATH];
    struct vfs_stat st;
    int ret;
    NTSTATUS ns;

    if (!bi)
        return STATUS_INVALID_PARAMETER;
    ns = ProbeForWriteIfUser(bi, sizeof(*bi), 1);
    if (ns != STATUS_SUCCESS)
        return ns;
    ns = nt_file_oa_name(oa, path, sizeof(path));
    if (ns != STATUS_SUCCESS)
        return ns;

    /* Resolve relative paths against the caller's cwd before the VFS call. */
    if (task_resolve_path(path, resolved, sizeof(resolved)) != 0)
        return STATUS_OBJECT_PATH_INVALID;

    /* Reading metadata by path needs unveil 'r' (the rpath pledge category is
     * enforced coarsely at the dispatcher). Denied paths look nonexistent. */
    if (pledge_user_mode() &&
        unveil_check(task_current(), resolved, UNVEIL_R) != STATUS_SUCCESS)
        return STATUS_ACCESS_DENIED;

    ret = vfs_stat(resolved, &st);
    if (ret != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    {
        FILE_BASIC_INFORMATION kbi;

        kbi.CreationTime = vfs_seconds_to_filetime(st.ctime);
        kbi.LastAccessTime = vfs_seconds_to_filetime(st.atime);
        kbi.LastWriteTime = vfs_seconds_to_filetime(st.mtime);
        kbi.ChangeTime = vfs_seconds_to_filetime(st.mtime);
        kbi.FileAttributes = (st.type == VFS_DIRECTORY)
            ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        kbi._pad = 0;
        return nt_put(bi, &kbi, sizeof(kbi));
    }
}

/* ---- NtCancelIoFile / NtCancelIoFileEx ---------------------------------- */

static NTSTATUS NtCancelIoFile_handler(uint64_t a1, uint64_t a2)
{
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    NTSTATUS ps = nt_file_probe(iosb);

    (void)a1;
    if (!NT_SUCCESS(ps))
        return ps;
    /* No async I/O queue yet -- all I/O is synchronous.
     * Return success (nothing to cancel). */
    return nt_file_done(iosb, STATUS_SUCCESS);
}

static NTSTATUS NtCancelIoFileEx_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a2;
    return NtCancelIoFile_handler(a1, a3);
}

/* ---- I/O Completion Ports -----------------------------------------------
 *
 * IOCP "handle" encoding: idx + 0x10000. Not a real Ob handle; a real
 * handle-table integration lands alongside the full I/O completion port
 * rewrite. For now the wide offset keeps IOCP handles distinguishable
 * from Ob handles at a glance when debugging.
 *
 * Lock: each port has an internal spinlock that protects head/tail/count
 * /entries. Added 2026-04-15 with the ALPC completion-list work when ALPC
 * started posting completion packets concurrently with user-mode NtSet/Remove.
 */

static IO_COMPLETION_PORT s_iocp_pool[16];
static uint32_t s_iocp_allocated;
static spinlock_t s_iocp_allocator_lock;   /* protects s_iocp_allocated */

static NTSTATUS iocp_index_from_handle(HANDLE h, uint32_t *out_idx)
{
    uint64_t val = (uint64_t)(uintptr_t)h;
    if (val < 0x10000u)
        return STATUS_INVALID_HANDLE;
    uint32_t idx = (uint32_t)(val - 0x10000u);
    uint64_t irqf;
    uint32_t allocated;
    spin_lock_irqsave(&s_iocp_allocator_lock, &irqf);
    allocated = s_iocp_allocated;
    spin_unlock_irqrestore(&s_iocp_allocator_lock, irqf);
    if (idx >= allocated)
        return STATUS_INVALID_HANDLE;
    *out_idx = idx;
    return STATUS_SUCCESS;
}

NTSTATUS io_completion_validate_handle(HANDLE iocp_handle)
{
    uint32_t idx;
    return iocp_index_from_handle(iocp_handle, &idx);
}

static NTSTATUS iocp_enqueue_locked_call(IO_COMPLETION_PORT *port,
                                         uint64_t key, uint64_t apc,
                                         NTSTATUS status, uint64_t info)
{
    uint64_t irqf;
    IO_COMPLETION_ENTRY *entry;

    spin_lock_irqsave(&port->lock, &irqf);
    if (port->count >= IOCP_MAX_ENTRIES) {
        spin_unlock_irqrestore(&port->lock, irqf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    entry = &port->entries[port->tail];
    entry->KeyContext = key;
    entry->ApcContext = apc;
    entry->IoStatus = status;
    entry->_pad = 0;
    entry->IoStatusInformation = info;
    port->tail = (port->tail + 1) % IOCP_MAX_ENTRIES;
    port->count++;
    spin_unlock_irqrestore(&port->lock, irqf);
    return STATUS_SUCCESS;
}

NTSTATUS io_completion_post(HANDLE iocp_handle, uint64_t key,
                            uint64_t apc, NTSTATUS status, uint64_t info)
{
    uint32_t idx;
    NTSTATUS st = iocp_index_from_handle(iocp_handle, &idx);
    if (!NT_SUCCESS(st))
        return st;
    return iocp_enqueue_locked_call(&s_iocp_pool[idx], key, apc,
                                    status, info);
}

static NTSTATUS NtCreateIoCompletion_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4)
{
    HANDLE *out = (HANDLE *)a1;
    uint64_t irqf;
    uint32_t idx;

    (void)a2; (void)a3; (void)a4;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    spin_lock_irqsave(&s_iocp_allocator_lock, &irqf);
    if (s_iocp_allocated >= 16) {
        spin_unlock_irqrestore(&s_iocp_allocator_lock, irqf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    /* Reserve the next slot but do NOT publish it to iocp_index_from_handle
     * (via s_iocp_allocated bump) until head/tail/count/lock are
     * initialized. Otherwise a concurrent NtSet/Remove or
     * io_completion_post could walk freshly-bumped storage with stale
     * head/tail/count values, or with lock.flag left at whatever the
     * zero-initialized static value was. Init-then-publish closes the
     * race; the allocator lock serializes it against other creators. */
    idx = s_iocp_allocated;
    s_iocp_pool[idx].head = 0;
    s_iocp_pool[idx].tail = 0;
    s_iocp_pool[idx].count = 0;
    s_iocp_pool[idx]._pad_count = 0;
    s_iocp_pool[idx].lock.flag = 0;
    s_iocp_allocated = idx + 1;
    spin_unlock_irqrestore(&s_iocp_allocator_lock, irqf);

    *out = (HANDLE)(uintptr_t)(idx + 0x10000u);
    return STATUS_SUCCESS;
}

static NTSTATUS NtSetIoCompletion_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                          uint64_t a4, uint64_t a5)
{
    uint32_t idx;
    NTSTATUS st;

    st = iocp_index_from_handle((HANDLE)(uintptr_t)a1, &idx);
    if (!NT_SUCCESS(st))
        return st;

    return iocp_enqueue_locked_call(&s_iocp_pool[idx], a2, a3,
                                    (NTSTATUS)(int32_t)a4, a5);
}

static NTSTATUS NtRemoveIoCompletion_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5)
{
    uint32_t idx;
    uint64_t *key_out = (uint64_t *)a2;
    uint64_t *apc_out = (uint64_t *)a3;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a4;
    IO_COMPLETION_PORT *port;
    IO_COMPLETION_ENTRY *entry;
    uint64_t irqf;
    NTSTATUS st;

    (void)a5; /* Timeout -- non-blocking for now */

    /* A completion is taken off the port only once its caller can be told
     * of it: the three outputs are probed before the dequeue. */
    st = nt_file_probe(iosb);
    if (NT_SUCCESS(st) && key_out)
        st = ProbeForWriteIfUser(key_out, sizeof(*key_out), 1);
    if (NT_SUCCESS(st) && apc_out)
        st = ProbeForWriteIfUser(apc_out, sizeof(*apc_out), 1);
    if (!NT_SUCCESS(st))
        return st;
    st = iocp_index_from_handle((HANDLE)(uintptr_t)a1, &idx);
    if (!NT_SUCCESS(st))
        return st;

    port = &s_iocp_pool[idx];
    spin_lock_irqsave(&port->lock, &irqf);
    if (port->count == 0) {
        spin_unlock_irqrestore(&port->lock, irqf);
        return STATUS_TIMEOUT;
    }
    entry = &port->entries[port->head];
    uint64_t e_key = entry->KeyContext;
    uint64_t e_apc = entry->ApcContext;
    NTSTATUS e_st  = entry->IoStatus;
    uint64_t e_info = entry->IoStatusInformation;
    port->head = (port->head + 1) % IOCP_MAX_ENTRIES;
    port->count--;
    spin_unlock_irqrestore(&port->lock, irqf);

    if (key_out)
        (void)nt_put(key_out, &e_key, sizeof(e_key));
    if (apc_out)
        (void)nt_put(apc_out, &e_apc, sizeof(e_apc));
    (void)nt_file_reply(iosb, (void *)0, (void *)0, 0, e_info, e_st);
    return STATUS_SUCCESS;
}

/* ---- NtCreateMailslotFile ----------------------------------------------- */

static NTSTATUS NtCreateMailslotFile_handler(void)
{
    /* Mailslots are one-way IPC; map to named pipe with read-only end */
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- NtReadFileScatter / NtWriteFileGather ------------------------------ */

static NTSTATUS NtReadFileScatter_handler(void)
{
    /* Scatter/gather requires page-aligned buffer segments.
     * Map to sequential reads when needed. */
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS NtWriteFileGather_handler(void)
{
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- Registration ------------------------------------------------------- */

void nt_file_register_ssdt(void)
{
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryInformationFile, NtQueryInformationFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetInformationFile, NtSetInformationFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtDeleteFile, NtDeleteFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtFlushBuffersFile, NtFlushBuffersFile_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtDeviceIoControlFile, NtDeviceIoControlFile_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtFsControlFile, NtFsControlFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtLockFile, NtLockFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtUnlockFile, NtUnlockFile_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtNotifyChangeDirectoryFile, NtNotifyChangeDirectoryFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryVolumeInformationFile, NtQueryVolumeInformationFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryAttributesFile, NtQueryAttributesFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtCancelIoFile, NtCancelIoFile_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtCancelIoFileEx, NtCancelIoFileEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateIoCompletion, NtCreateIoCompletion_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetIoCompletion, NtSetIoCompletion_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtRemoveIoCompletion, NtRemoveIoCompletion_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtCreateMailslotFile, NtCreateMailslotFile_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtReadFileScatter, NtReadFileScatter_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtWriteFileGather, NtWriteFileGather_handler));

    klog(LOG_INFO, "nt", "NT file metadata: 19 handlers registered (S13)");
}
