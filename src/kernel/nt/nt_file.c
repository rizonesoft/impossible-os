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
#include "kernel/nt/filetime.h"
#include "kernel/nt/nt_unicode.h"   /* nt_wname_to_utf8 / nt_utf8_to_wname */
#include "kernel/nt/nt_rtlstr.h"      /* rtl_upcase_char: the compiled fold file names use */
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

FILETIME nt_file_vfs_time(uint32_t secs)
{
    return filetime_from_unix_seconds_checked(secs);
}

/* A decoded native path as the VFS takes it: the \\??\\ prefix of the DOS
 * device namespace removed, so "\\??\\X:\\a" and "X:\\a" name one file in
 * every call, and an empty name refused, never read as the current directory. */
NTSTATUS nt_file_path_normalize(char *path)
{
    if (path[0] == '\\' && path[1] == '?' && path[2] == '?' && path[3] == '\\') {
        uint32_t i, j = 0;

        for (i = 4; path[i]; i++)
            path[j++] = path[i];
        path[j] = '\0';
    }
    return path[0] ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

/* The UTF-8 path a caller's OBJECT_ATTRIBUTES names, in out[cap], for every
 * native file call that takes a name (create and open, delete, the attribute
 * queries), so they all resolve one name to one file. The attributes, the
 * UNICODE_STRING and the name's units are each copied in by previous mode
 * before they are read, so a user pointer is never dereferenced in place and
 * each field is read once; the name then crosses to UTF-8 through
 * nt_wname_to_utf8, which refuses an embedded NUL or an unpaired surrogate.
 * The \??\ prefix (the DOS device namespace) is dropped, leaving the drive
 * path. An empty name, before or after the prefix, names nothing: it is never
 * resolved against the current directory. */
NTSTATUS nt_file_oa_path(const OBJECT_ATTRIBUTES *uoa, char *out, uint32_t cap)
{
    OBJECT_ATTRIBUTES koa;
    UNICODE_STRING kus;
    uint16_t wname[VFS_MAX_PATH];
    NTSTATUS st;

    if (!uoa || !out || cap == 0)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&koa, uoa, sizeof(koa));
    if (!NT_SUCCESS(st))
        return st;
    if (!koa.ObjectName)
        return STATUS_INVALID_PARAMETER;
    /* A name relative to a directory handle is not resolved yet: refused
     * rather than read against the current directory (section 50). */
    if (koa.RootDirectory)
        return STATUS_NOT_SUPPORTED;
    st = nt_get(&kus, koa.ObjectName, sizeof(kus));
    if (!NT_SUCCESS(st))
        return st;
    if (!kus.Buffer)
        return STATUS_INVALID_PARAMETER;
    if ((kus.Length & 1u) || kus.Length > kus.MaximumLength)
        return STATUS_OBJECT_NAME_INVALID;
    /* A UTF-8 name has at least as many bytes as it has units. */
    if (kus.Length > sizeof(wname) || (uint32_t)kus.Length / 2u + 1u > cap)
        return STATUS_NAME_TOO_LONG;
    st = nt_get(wname, kus.Buffer, kus.Length);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_wname_to_utf8(wname, (uint32_t)kus.Length / 2u, out, cap, (uint32_t *)0);
    if (!NT_SUCCESS(st))
        return st;
    return nt_file_path_normalize(out);
}

/* ---- The FileName expression of NtQueryDirectoryFile ------------------- */

/* A UTF-8 name as folded UTF-16 units in out[NT_DIR_EXPR_MAX + 1], ending in
 * 0. The count, or -1 for a name longer than a component: it matches nothing.
 * Bytes that are not UTF-8 stand for U+FFFD, as a listing shows them. */
static int nt_name_units(const char *name, uint16_t *out)
{
    uint32_t len, i;
    int n;

    for (len = 0; len <= VFS_MAX_NAME && name[len]; len++)
        ;
    if (len > VFS_MAX_NAME)
        return -1;
    n = nt_utf8_to_wname(name, len, out, NT_DIR_EXPR_MAX);
    if (n < 0)
        return -1;
    for (i = 0; i < (uint32_t)n; i++)
        out[i] = rtl_upcase_char(out[i]);   /* as FAT32 lookup folds; never a loaded table */
    out[n] = 0;
    return n;
}

int nt_name_in_expression(const uint16_t *expr, const char *name)
{
    /* One row of reachable name positions per expression unit: the
     * expression consumed so far can end at name position p when row[p] is set.
     * O(expression x name), no backtracking, whatever the run of stars. */
    uint8_t rows[2][NT_DIR_EXPR_MAX + 2];
    uint16_t nm[NT_DIR_EXPR_MAX + 1];
    uint8_t *cur = rows[0], *nxt = rows[1];
    uint32_t n, p, q, last_dot, fill;
    int any, got;

    if (!expr || !name)
        return 0;
    if (expr[0] == '*' && expr[1] == 0)
        return 1;
    got = nt_name_units(name, nm);
    if (got < 0)
        return 0;
    n = (uint32_t)got;
    /* Literals and '?' alone match one name position each: one pass, not a
     * row per unit. */
    for (p = 0; expr[p]; p++)
        if (expr[p] == '*' || expr[p] == DOS_STAR || expr[p] == DOS_QM || expr[p] == DOS_DOT)
            break;
    if (!expr[p]) {
        if (p != n)
            return 0;
        for (p = 0; p < n; p++)
            if (expr[p] != '?' && nm[p] != expr[p])
                return 0;
        return 1;
    }
    last_dot = n;   /* none */
    for (p = 0; p < n; p++)
        if (nm[p] == '.')
            last_dot = p;

    memset(cur, 0, n + 1);
    cur[0] = 1;
    for (; *expr; expr++) {
        uint16_t e = *expr;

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
                if (p == n || nm[p] == '.')
                    nxt[p] = 1;
                else
                    nxt[p + 1] = 1;
                any = 1;
            } else if (e == DOS_DOT) {
                if (p == n) {
                    nxt[p] = 1;
                    any = 1;
                } else if (nm[p] == '.') {
                    nxt[p + 1] = 1;
                    any = 1;
                }
            } else if (p < n && (e == '?' || nm[p] == e)) {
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
    /* One snapshot of the counted string, then of its units. */
    st = nt_get(&us, (const void *)user_name, sizeof(us));
    if (!NT_SUCCESS(st))
        return st;
    if (us.Length == 0)
        return STATUS_SUCCESS;
    if (!us.Buffer)
        return STATUS_ACCESS_VIOLATION;
    if ((us.Length & 1) || us.Length > us.MaximumLength || us.Length > sizeof(n->wide)) {
        /* Malformed or too long to keep: rejected only by a query that would
         * use it, but its declared units are still the caller's memory to
         * prove before the Event. */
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

NTSTATUS nt_dir_name_expr(const NT_DIR_NAME *n, uint16_t *out)
{
    uint32_t i, units;
    NTSTATUS st;

    if (!n || !n->present || (!n->bytes && n->defer == STATUS_SUCCESS)) {
        out[0] = '*';
        out[1] = 0;
        return STATUS_SUCCESS;
    }
    /* A kept format error is always a failure: a success-class status here
     * would hand back an expression that was never written. */
    if (n->defer != STATUS_SUCCESS)
        return NT_SUCCESS(n->defer) ? STATUS_OBJECT_NAME_INVALID : n->defer;
    units = n->bytes / 2u;
    st = nt_wname_check(n->wide, units);
    if (!NT_SUCCESS(st))
        return st;
    for (i = 0; i < units; i++)
        out[i] = rtl_upcase_char(n->wide[i]);
    out[units] = 0;
    return STATUS_SUCCESS;
}

NTSTATUS nt_dir_expr_from_user(uint64_t user_name, uint16_t *out)
{
    NT_DIR_NAME n;
    NTSTATUS st = nt_dir_name_capture(user_name, &n);

    return NT_SUCCESS(st) ? nt_dir_name_expr(&n, out) : st;
}

NTSTATUS nt_dir_search_expr(FILE_OBJECT *fo, const NT_DIR_NAME *name,
                            const uint16_t **expr, int *first)
{
    uint16_t captured[NT_DIR_EXPR_MAX + 1];
    uint16_t *mine, *seen;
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
    mine = (uint16_t *)kmalloc((len + 1u) * sizeof(uint16_t));
    if (!mine)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(mine, captured, (len + 1u) * sizeof(uint16_t));

    /* Two first queries racing on one handle: one expression is kept, and the
     * call that loses takes the winner's. */
    seen = (uint16_t *)0;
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
        bi.CreationTime = nt_file_vfs_time(st.ctime);
        bi.LastAccessTime = nt_file_vfs_time(st.atime);
        bi.LastWriteTime = nt_file_vfs_time(st.mtime);
        bi.ChangeTime = nt_file_vfs_time(st.mtime);
        bi.FileAttributes = ((st.type & VFS_DIRECTORY) != 0)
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
        si.Directory = ((st.type & VFS_DIRECTORY) != 0) ? 1 : 0;
        return nt_file_reply(iosb, info, &si, sizeof(si), sizeof(si), STATUS_SUCCESS);
    }
    case FileNameInformation: {
        FILE_NAME_INFORMATION ni;
        char name[VFS_MAX_NAME];
        uint32_t len, avail_units, copy_units;
        int full_units;
        NTSTATUS status;
        if (length < sizeof(uint32_t))
            return STATUS_BUFFER_TOO_SMALL;
        /* One snapshot of the name, copied under the lock a rename writes it
         * under, then converted and sized once: a rename beside the query
         * gives the old name or the new, never a mix of the two. */
        if (vfs_node_name(fo->vfs_node, name, sizeof(name)) != 0)
            return STATUS_IO_DEVICE_ERROR;
        for (len = 0; name[len]; len++)
            ;
        full_units = nt_utf8_to_wname(name, len, ni.FileName, (uint32_t)(sizeof(ni.FileName) / sizeof(uint16_t)));
        if (full_units < 0)
            return STATUS_IO_DEVICE_ERROR;
        /* Win11 ZwQueryInformationFile contract: FileNameLength is the FULL
         * required byte length even when the buffer only held part of it, so
         * a grow-and-retry caller learns the real size. On truncation report
         * STATUS_BUFFER_OVERFLOW, not SUCCESS. */
        avail_units = (length - sizeof(uint32_t)) / sizeof(uint16_t);
        copy_units = (avail_units < (uint32_t)full_units) ? avail_units : (uint32_t)full_units;
        /* A partial copy never ends on a high surrogate whose pair it cut. */
        if (copy_units < (uint32_t)full_units && copy_units > 0 &&
            ni.FileName[copy_units - 1] >= 0xD800 && ni.FileName[copy_units - 1] <= 0xDBFF)
            copy_units--;
        ni.FileNameLength = (uint32_t)full_units * 2u;
        status = (copy_units < (uint32_t)full_units) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
        return nt_file_reply(iosb, info, &ni, (uint32_t)sizeof(uint32_t) + copy_units * 2u,
                             sizeof(uint32_t) + copy_units * 2u, status);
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
        noi.CreationTime = nt_file_vfs_time(st.ctime);
        noi.LastAccessTime = nt_file_vfs_time(st.atime);
        noi.LastWriteTime = nt_file_vfs_time(st.mtime);
        noi.ChangeTime = nt_file_vfs_time(st.mtime);
        noi.AllocationSize = (st.size + 4095) & ~(uint64_t)4095;
        noi.EndOfFile = st.size;
        noi.FileAttributes = ((st.type & VFS_DIRECTORY) != 0)
            ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        return nt_file_reply(iosb, info, &noi, sizeof(noi), sizeof(noi), STATUS_SUCCESS);
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}

/* ---- NtSetInformationFile ----------------------------------------------- */

/* A time of FileBasicInformation as the filesystem's Unix seconds: 0 leaves the time alone, as
 * do -1 and -2 (which on Windows stop and resume the handle's own updates of it), and a time the
 * filesystem cannot hold (before 1970, or past 2106) is refused rather than wrapped. */
static int nt_file_basic_time(FILETIME ft, filetime_t *out, const filetime_t **use)
{
    uint64_t secs;

    *use = (const filetime_t *)0;
    if (ft == 0 || ft == (FILETIME)-1 || ft == (FILETIME)-2)
        return 0;
    if (ft < FILETIME_EPOCH_OFFSET_100NS)
        return -1;
    secs = filetime_to_unix_seconds(ft);
    if (secs == 0 || secs > 0xFFFFFFFFull)
        return -1;
    out->seconds = (uint32_t)secs;
    *use = out;
    return 0;
}

/* Apply FileBasicInformation. A zero time or attribute field means "leave this alone" in the NT
 * contract; each such time reaches the filesystem as NULL, which is how set_times spells that.
 * Every field is checked before any is applied, and the attributes, which a filesystem may refuse,
 * go first: a refused request changes nothing. */
NTSTATUS nt_file_apply_basic_info(struct vfs_node *node, const FILE_BASIC_INFORMATION *bi)
{
    filetime_t ct, mt, at, xt;
    const filetime_t *cp, *mp, *ap, *xp;

    /* ChangeTime too is checked, though no filesystem here keeps one: a bad value refuses the
     * whole request, and a good one alone changes nothing, as on FAT under Windows. */
    if (nt_file_basic_time(bi->CreationTime, &ct, &cp) != 0 ||
        nt_file_basic_time(bi->LastWriteTime, &mt, &mp) != 0 ||
        nt_file_basic_time(bi->LastAccessTime, &at, &ap) != 0 ||
        nt_file_basic_time(bi->ChangeTime, &xt, &xp) != 0)
        return STATUS_INVALID_PARAMETER;
    (void)xp;
    if (!cp && !mp && !ap && !bi->FileAttributes)
        return STATUS_SUCCESS;
    /* Neither is done when one of them cannot be. */
    if (((cp || mp || ap) && (!node->ops || !node->ops->set_times)) ||
        (bi->FileAttributes && (!node->ops || !node->ops->set_attr)))
        return STATUS_NOT_SUPPORTED;
    if (node->ops->set_basic)       /* one change, all of it or none */
        return node->ops->set_basic(node, cp, mp, ap, bi->FileAttributes) == 0 ? STATUS_SUCCESS
                                                                                : STATUS_UNSUCCESSFUL;
    if (bi->FileAttributes && node->ops->set_attr(node, bi->FileAttributes) != 0)
        return STATUS_UNSUCCESSFUL;
    if ((cp || mp || ap) && node->ops->set_times(node, cp, mp, ap) != 0)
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
        if (!ob_file_handle_may(&seen, VFS_O_WRITE))
            return STATUS_ACCESS_DENIED;
        break;
    case FileDispositionInformation:
    case FileRenameInformation:
        /* Deleting or renaming takes the DELETE right, as on Windows (a
         * rename removes the source name): the open then holds the delete
         * reservation other handles' sharing can refuse. Write access alone
         * renames nothing. */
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
        char new_name[VFS_MAX_NAME];
        char dst_path[VFS_MAX_PATH];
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
        /* The new name as UTF-8: an embedded NUL or an unpaired surrogate is
         * refused before any rename, as NtDeleteFile refuses it, so a rename
         * target never aliases another name. */
        rns = nt_wname_to_utf8(ri.FileName, fnl / 2u, new_name, sizeof(new_name), (uint32_t *)0);
        if (rns != STATUS_SUCCESS)
            return rns;
        /* The name is one entry of the source's directory, by the rules
         * Windows gives every file name: "." and "..", a separator, a control
         * character and " * : < > ? | are STATUS_OBJECT_NAME_INVALID before
         * the driver is asked, so a caller learns the name is wrong rather
         * than that the rename failed. (A full path, a move between folders,
         * is section 50's.) */
        {
            static const char refused[] = "\"*/:<>?\\|";
            uint32_t q;
            int r;

            if (new_name[0] == '.' && (new_name[1] == '\0' || (new_name[1] == '.' && new_name[2] == '\0')))
                return STATUS_OBJECT_NAME_INVALID;
            for (q = 0; new_name[q]; q++) {
                if ((uint8_t)new_name[q] < 0x20u)
                    return STATUS_OBJECT_NAME_INVALID;
                for (r = 0; refused[r]; r++)
                    if (new_name[q] == refused[r])
                        return STATUS_OBJECT_NAME_INVALID;
            }
        }
        /* The destination is the source's directory and the new name. It is
         * built whether or not the task is unveiled: a name the native path
         * calls could not spell again is refused before the directory changes,
         * never made. Without the source path it cannot be checked, so the
         * rename is refused rather than made unchecked. */
        {
            const char *src_path = fo->path;   /* authoritative canonical path */
            uint32_t cut, j, k, namelen, plen;

            if (!src_path || src_path[0] == '\0')
                return (pledge_user_mode() &&
                        __atomic_load_n(&task_current()->unveil_active, __ATOMIC_ACQUIRE))
                       ? STATUS_ACCESS_DENIED : STATUS_INSUFFICIENT_RESOURCES;
            for (plen = 0; src_path[plen]; plen++)
                ;
            cut = plen;
            while (cut > 0 && src_path[cut - 1] != '\\')
                cut--;                         /* strip the source's last component */
            for (namelen = 0; new_name[namelen]; namelen++)
                ;
            if (cut + namelen >= VFS_MAX_PATH)
                return STATUS_NAME_TOO_LONG;
            j = 0;
            for (k = 0; k < cut; k++)
                dst_path[j++] = src_path[k];
            for (k = 0; k < namelen; k++)
                dst_path[j++] = new_name[k];
            dst_path[j] = '\0';
        }
        /* Unveil the DESTINATION, not just the (already-open) source: a rename
         * to a sibling name would otherwise escape a file-granularity unveil. */
        if (pledge_user_mode() &&
            __atomic_load_n(&task_current()->unveil_active, __ATOMIC_ACQUIRE) &&
            unveil_check(task_current(), dst_path, UNVEIL_C) != STATUS_SUCCESS)
            return STATUS_ACCESS_DENIED;
        /* Rename must be supported by the FS; a node with no parent/rename op
         * cannot be renamed -- report the failure instead of a false success
         * that would also wrongly poison the handle's path below. */
        if (!node->parent || !node->parent->ops || !node->parent->ops->rename)
            return STATUS_NOT_SUPPORTED;
        /* An open file cannot take another's place yet: one in the way stays. The driver
         * renames the file that is open where it can: its name may open another. */
        if ((node->ops && node->ops->rename_open
                 ? node->ops->rename_open(node, new_name, 0)
                 : node->parent->ops->rename(node->parent, node->name, new_name, 0)) != 0)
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
    char path[VFS_MAX_PATH];
    char resolved[VFS_MAX_PATH];
    int ret;
    NTSTATUS ns;

    ns = nt_file_oa_path(oa, path, sizeof(path));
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

/* The smallest buffer each volume class takes, as the I/O manager of Windows
 * checks it: the size of its structure with a one-character name. A shorter
 * buffer is STATUS_INFO_LENGTH_MISMATCH and nothing is written. */
#define FS_VOLUME_INFO_MIN     24u   /* FILE_FS_VOLUME_INFORMATION */
#define FS_SIZE_INFO_MIN       24u   /* FILE_FS_SIZE_INFORMATION */
#define FS_ATTRIBUTE_INFO_MIN  16u   /* FILE_FS_ATTRIBUTE_INFORMATION */
#define FS_FULL_SIZE_INFO_MIN  32u   /* FILE_FS_FULL_SIZE_INFORMATION */
_Static_assert(sizeof(FILE_FS_SIZE_INFORMATION) == FS_SIZE_INFO_MIN, "FILE_FS_SIZE_INFORMATION is 24 bytes");
_Static_assert(sizeof(FILE_FS_FULL_SIZE_INFORMATION) == FS_FULL_SIZE_INFO_MIN, "the full size class is 32 bytes");
_Static_assert(__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) == 12,
               "FileSystemName follows three ULONGs");
_Static_assert(VFS_FS_CASE_SENSITIVE == FILE_CASE_SENSITIVE_SEARCH &&
               VFS_FS_CASE_PRESERVED == FILE_CASE_PRESERVED_NAMES &&
               VFS_FS_UNICODE_ON_DISK == FILE_UNICODE_ON_DISK && VFS_FS_READ_ONLY == FILE_READ_ONLY_VOLUME,
               "the VFS volume flags are the Windows values");

/* The facts of the handle's volume, or the status a failed query is. */
static NTSTATUS nt_volume_query(struct vfs_node *node, struct vfs_volume_info *vi, uint32_t want)
{
    int rc = vfs_volume_info(node, vi, want);

    if (rc == VFS_VOLINFO_UNSUPPORTED)
        return STATUS_INVALID_DEVICE_REQUEST;
    return rc == 0 ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS NtQueryVolumeInformationFile_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                     uint64_t a4, uint64_t a5)
{
    HANDLE fh = (HANDLE)(int32_t)a1;
    IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)a2;
    void *buf = (void *)a3;
    uint32_t length = (uint32_t)a4;
    uint32_t fs_class = (uint32_t)a5;
    struct vfs_volume_info info;
    struct vfs_node *node;
    FILE_OBJECT *fo;
    NTSTATUS ps = nt_file_probe(iosb);

    if (!NT_SUCCESS(ps))
        return ps;
    fo = file_from_handle(fh);
    /* One read of the node: every class asks the same node, never a second
     * load of a field the last handle's close may clear. Holding the file
     * open while it is used is the handle pin of 02-kernel-core/TODO-05
     * section 3. */
    node = fo ? __atomic_load_n(&fo->vfs_node, __ATOMIC_ACQUIRE) : (struct vfs_node *)0;
    if (!node)
        return STATUS_INVALID_HANDLE;

    if (!buf)
        return STATUS_INVALID_PARAMETER;

    switch (fs_class) {
    case FileFsSizeInformation: {
        FILE_FS_SIZE_INFORMATION si = {0};
        if (length < FS_SIZE_INFO_MIN)
            return STATUS_INFO_LENGTH_MISMATCH;
        ps = nt_volume_query(node, &info, VFS_VOLINFO_SIZE);
        if (!NT_SUCCESS(ps))
            return ps;
        si.TotalAllocationUnits = info.total_units;
        si.AvailableAllocationUnits = info.free_units;
        si.SectorsPerAllocationUnit = info.sectors_per_unit;
        si.BytesPerSector = info.bytes_per_sector;
        return nt_file_reply(iosb, buf, &si, sizeof(si), sizeof(si), STATUS_SUCCESS);
    }
    case FileFsFullSizeInformation: {
        /* No per-user quota exists, so what the caller may use is what is free. */
        FILE_FS_FULL_SIZE_INFORMATION fi = {0};
        if (length < FS_FULL_SIZE_INFO_MIN)
            return STATUS_INFO_LENGTH_MISMATCH;
        ps = nt_volume_query(node, &info, VFS_VOLINFO_SIZE);
        if (!NT_SUCCESS(ps))
            return ps;
        fi.TotalAllocationUnits = info.total_units;
        fi.CallerAvailableAllocationUnits = info.free_units;
        fi.ActualAvailableAllocationUnits = info.free_units;
        fi.SectorsPerAllocationUnit = info.sectors_per_unit;
        fi.BytesPerSector = info.bytes_per_sector;
        return nt_file_reply(iosb, buf, &fi, sizeof(fi), sizeof(fi), STATUS_SUCCESS);
    }
    case FileFsVolumeInformation: {
        /* As the FAT driver of Windows: the label's bytes that fit after the
         * fixed part are copied, VolumeLabelLength is the whole label's, and
         * a cut label is STATUS_BUFFER_OVERFLOW with Information the bytes
         * written. */
        FILE_FS_VOLUME_INFORMATION vi = {0};
        const uint32_t hdr =
            (uint32_t)__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
        char label[VFS_MAX_NAME];
        uint32_t label_bytes, copy, len;
        int units;
        if (length < FS_VOLUME_INFO_MIN)
            return STATUS_INFO_LENGTH_MISMATCH;
        ps = nt_volume_query(node, &info, 0);
        if (!NT_SUCCESS(ps))
            return ps;
        if (vfs_volume_label(node, label, sizeof(label)) != 0)
            return STATUS_IO_DEVICE_ERROR;
        for (len = 0; label[len]; len++)
            ;
        units = nt_utf8_to_wname(label, len, vi.VolumeLabel,
                                 (uint32_t)(sizeof(vi.VolumeLabel) / sizeof(uint16_t)));
        if (units < 0)
            return STATUS_IO_DEVICE_ERROR;
        label_bytes = (uint32_t)units * 2u;
        copy = length - hdr >= label_bytes ? label_bytes : length - hdr;
        vi.VolumeCreationTime = filetime_from_unix_seconds_checked(info.created_unix);
        vi.VolumeSerialNumber = info.serial;
        vi.SupportsObjects = info.supports_objects;
        vi.VolumeLabelLength = label_bytes;
        return nt_file_reply(iosb, buf, &vi, hdr + copy, hdr + copy,
                             copy == label_bytes ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW);
    }
    case FileFsAttributeInformation: {
        /* As the FAT driver of Windows: FileSystemNameLength is the bytes of
         * the name that fit, and a cut name is STATUS_BUFFER_OVERFLOW. */
        FILE_FS_ATTRIBUTE_INFORMATION ai = {0};
        const uint32_t hdr =
            (uint32_t)__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
        uint32_t name_bytes, copy, i;
        if (length < FS_ATTRIBUTE_INFO_MIN)
            return STATUS_INFO_LENGTH_MISMATCH;
        ps = nt_volume_query(node, &info, 0);
        if (!NT_SUCCESS(ps))
            return ps;
        for (i = 0; i + 1u < VFS_FSNAME_MAX && info.fs_name[i]; i++)
            ai.FileSystemName[i] = (uint16_t)(uint8_t)info.fs_name[i];
        name_bytes = i * 2u;
        copy = length - hdr >= name_bytes ? name_bytes : length - hdr;
        ai.FileSystemAttributes = info.fs_flags;
        ai.MaximumComponentNameLength = info.max_component;
        ai.FileSystemNameLength = copy;
        return nt_file_reply(iosb, buf, &ai, hdr + copy, hdr + copy,
                             copy == name_bytes ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW);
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
    char path[VFS_MAX_PATH];
    char resolved[VFS_MAX_PATH];
    struct vfs_stat st;
    int ret;
    NTSTATUS ns;

    if (!bi)
        return STATUS_INVALID_PARAMETER;
    ns = ProbeForWriteIfUser(bi, sizeof(*bi), 1);
    if (ns != STATUS_SUCCESS)
        return ns;
    ns = nt_file_oa_path(oa, path, sizeof(path));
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

        kbi.CreationTime = nt_file_vfs_time(st.ctime);
        kbi.LastAccessTime = nt_file_vfs_time(st.atime);
        kbi.LastWriteTime = nt_file_vfs_time(st.mtime);
        kbi.ChangeTime = nt_file_vfs_time(st.mtime);
        kbi.FileAttributes = ((st.type & VFS_DIRECTORY) != 0)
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
