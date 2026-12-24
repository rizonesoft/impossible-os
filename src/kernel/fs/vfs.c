/* ============================================================================
 * vfs.c -- Virtual Filesystem with Windows-style Drive Letters
 *
 * Implements a VFS layer that:
 *   - Mounts filesystem drivers at drive letters (A:\, C:\, D:\, etc.)
 *   - Parses backslash-separated paths (C:\Users\Default\file.txt)
 *   - Dispatches file operations to the appropriate FS driver
 *
 * Drive letter assignment convention:
 *   A:\ -- EFI System Partition (FAT32, read-only after boot)
 *   C:\ -- Root OS partition (IXFS)
 *   D:\, E:\… -- Additional drives / USB
 * ============================================================================ */

#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/mutex.h"
#include "kernel/panic.h"
#include "kernel/printk.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nls_cp.h"
#include "kernel/security/default_sds.h"

/* Drive mount table: one entry per drive letter A-Z */
struct drive_mount {
    uint8_t             mounted;   /* 1 if a FS is mounted here */
    char                letter;    /* drive letter 'A'-'Z' */
    struct vfs_fs_driver *driver;  /* filesystem driver */
    struct vfs_node     *root;     /* root directory node */
};

static struct drive_mount mounts[VFS_MAX_DRIVES];

/* --- Internal: convert drive letter to index --- */
static int drive_index(char letter)
{
    if (letter >= 'a' && letter <= 'z')
        letter -= 32;   /* to uppercase */
    if (letter < 'A' || letter > 'Z')
        return -1;
    return letter - 'A';
}

/* --- Internal: parse drive letter from path --- */
/* Returns the drive index and sets *rest to point after "X:\" */
static int parse_drive(const char *path, const char **rest)
{
    int idx;

    /* Path must be at least 3 chars: "X:\" or "X:/" */
    if (!path || !path[0] || path[1] != ':')
        return -1;

    if (path[2] != '\\' && path[2] != '/' && path[2] != '\0')
        return -1;

    idx = drive_index(path[0]);
    if (idx < 0)
        return -1;

    /* Point rest to the path after "X:\" */
    if (path[2] == '\\' || path[2] == '/')
        *rest = &path[3];
    else
        *rest = &path[2];

    return idx;
}

/* --- Internal: string helpers --- */

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static uint32_t str_len(const char *s)
{
    uint32_t len = 0;
    while (s[len]) len++;
    return len;
}

static void str_copy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* --- Public: uppercase fold for comparing paths without regard to case --- */

int vfs_path_fold(const char *in, char *out, uint32_t max)
{
    uint32_t n = 0;

    while (*in) {
        const char *was = in;
        uint8_t ch[NLS_CP_UTF8_MAX_CHAR];
        uint32_t c = 0;
        int i, len = 1, ok = nls_utf8_fold_next(&in, &c);

        if (ok < 0) {
            in++;                        /* not UTF-8: the byte as it is */
            ch[0] = (uint8_t)*was;
        } else if (c < 0x10000u) {
            uint16_t unit = (uint16_t)c;

            len = nls_cp_utf16_to_utf8(&unit, 1, ch, sizeof(ch), NLS_CP_REPLACE);
        } else {
            for (len = 0; was + len < in; len++)
                ch[len] = (uint8_t)was[len];
        }
        if (len <= 0 || n + (uint32_t)len >= max) {
            out[0] = '\0';
            return -1;
        }
        for (i = 0; i < len; i++)
            out[n++] = (char)ch[i];
    }
    out[n] = '\0';
    return 0;
}

/* --- Public: resolve a relative/absolute path against a working directory ---
 * Produces a canonical absolute path with "." / ".." collapsed and no escape
 * above the drive root. See the contract in vfs.h. Pure: no task/global state,
 * so it is safe to call on any CPU without locking (the caller owns cwd). */
int vfs_resolve_path(const char *cwd, const char *in, char *out, uint32_t out_size)
{
    char work[VFS_MAX_PATH * 2];
    uint32_t wi = 0;
    uint32_t oi;
    const char *p;
    char drive;
    int cc;

    if (!cwd || !in || !out || out_size < 4)   /* room for "X:\\" + NUL */
        return -1;

    /* --- Phase 1: assemble `work` = the path tail relative to the drive root,
     * and pick the drive letter. Three input shapes: absolute "X:\\...",
     * root-relative "\\foo", and relative "foo\\bar" / ".." --- */
    if (in[0] && in[1] == ':') {
        cc = (unsigned char)in[0];
        if (!((cc >= 'A' && cc <= 'Z') || (cc >= 'a' && cc <= 'z')))
            return -1;
        drive = (char)((cc >= 'a') ? cc - 32 : cc);
        p = &in[2];                             /* tokenizer eats any leading sep */
    } else {
        /* cwd must be a valid absolute path for both relative shapes. */
        cc = (unsigned char)cwd[0];
        if (cwd[0] == '\0' || cwd[1] != ':')
            return -1;
        drive = (char)((cc >= 'a') ? cc - 32 : cc);
        if (in[0] == '\\' || in[0] == '/') {
            p = in;                             /* root-relative: reset to root */
        } else {
            /* relative: seed work with the cwd tail (after "X:"), then join in */
            const char *q = &cwd[2];
            while (*q) {
                if (wi >= sizeof(work) - 1) return -1;
                work[wi++] = *q++;
            }
            if (wi >= sizeof(work) - 1) return -1;
            work[wi++] = '\\';
            p = in;
        }
    }
    while (*p) {
        if (wi >= sizeof(work) - 1) return -1;
        work[wi++] = *p++;
    }
    work[wi] = '\0';

    /* --- Phase 2: normalize component-by-component into `out`, which starts as
     * "X:" (no trailing separator) and grows one "\\component" at a time --- */
    out[0] = drive;
    out[1] = ':';
    oi = 2;
    out[oi] = '\0';

    p = work;
    while (*p) {
        const char *start;
        uint32_t len, k;

        while (*p == '\\' || *p == '/')         /* skip separators / empties */
            p++;
        if (!*p)
            break;
        start = p;
        while (*p && *p != '\\' && *p != '/')
            p++;
        len = (uint32_t)(p - start);

        if (len >= VFS_MAX_NAME)                 /* walk_path would truncate -> alias; reject */
            return -1;
        if (len == 1 && start[0] == '.')
            continue;                           /* "." -> no-op */
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            while (oi > 2 && out[oi - 1] != '\\')   /* pop last component */
                oi--;
            if (oi > 2)
                oi--;                           /* drop the separator too */
            out[oi] = '\0';
            continue;                           /* never pops above "X:" */
        }
        if (oi + 1 + len >= out_size)           /* sep + component + NUL */
            return -1;
        out[oi++] = '\\';
        for (k = 0; k < len; k++)
            out[oi++] = start[k];
        out[oi] = '\0';
    }

    if (oi == 2) {                              /* bare drive -> "X:\\" */
        out[oi++] = '\\';
        out[oi] = '\0';
    }
    return 0;
}

/* --- Internal: walk a path from a root node --- */
/* 1 when two names are one to the case-insensitive file systems. */
static int names_equal(const char *a, const char *b)
{
    uint32_t ca, cb;

    do {
        ca = nls_name_fold_next(&a);
        cb = nls_name_fold_next(&b);
    } while (ca == cb && ca != 0);
    return ca == cb;
}

/* "." and "..", which no path may hold here: vfs_resolve_path() takes them out of what a
 * program asks for, and a folder lists them for itself. Taken as names, a delete of
 * "sub\\." would free the folder "sub" and leave the entry that names it. */
static int part_is_dots(const char *part, uint32_t len)
{
    return part[0] == '.' && (len == 1u || (len == 2u && part[1] == '.'));
}

/* Splits path by backslash, up to its end or to `end`, and walks each component via
 * finddir. With `listed`, a part has to be the name its directory lists the entry by, not
 * its 8.3 alias. A part longer than any name is in no directory: cut to fit, it would be
 * the name of another file. */
static struct vfs_node *walk_parts(struct vfs_node *root, const char *path, const char *end, int listed)
{
    struct vfs_node *current = root;
    char component[VFS_MAX_NAME];
    uint32_t ci = 0;
    const char *p = path;

    /* Empty path = root */
    if (!path || !path[0])
        return root;

    while (1) {
        if (p == end || *p == '\\' || *p == '/' || *p == '\0') {
            if (ci > 0) {
                component[ci] = '\0';
                if (part_is_dots(component, ci))
                    return (struct vfs_node *)0;

                /* Look up this component in the current directory */
                if (!current->ops || !current->ops->finddir)
                    return (struct vfs_node *)0;

                current = current->ops->finddir(current, component);
                if (!current || (listed && current->name[0] && !names_equal(current->name, component)))
                    return (struct vfs_node *)0;

                ci = 0;
            }

            if (p == end || *p == '\0')
                break;
        } else {
            if (ci == VFS_MAX_NAME - 1)
                return (struct vfs_node *)0;
            component[ci++] = *p;
        }
        p++;
    }

    return current;
}

static struct vfs_node *walk_path(struct vfs_node *root, const char *path)
{
    return walk_parts(root, path, (const char *)0, 0);
}

/* Every part of `path` can be a name: not too long for one, and not "." or "..". */
static int parts_fit(const char *path)
{
    uint32_t len = 0;

    for (;; path++) {
        if (*path && *path != '\\' && *path != '/') {
            if (++len >= VFS_MAX_NAME)
                return 0;
            continue;
        }
        if (len != 0 && part_is_dots(path - len, len))
            return 0;
        if (!*path)
            return 1;
        len = 0;
    }
}

/* The last part of `path`, which is all of it when it has no separator. */
static const char *last_part(const char *path)
{
    const char *name = path;

    for (; *path; path++)
        if (*path == '\\' || *path == '/')
            name = path + 1;
    return name;
}

/* The directory that holds the last part, `name`, of `path`; none when a part of the path,
 * `name` too, is too long to open anything by. */
static struct vfs_node *walk_parent(struct vfs_node *root, const char *path, const char *name)
{
    return parts_fit(path) ? walk_parts(root, path, name, 0) : (struct vfs_node *)0;
}

/* --- Public: a path in the spelling its directories hold --- */

int vfs_path_true(const char *path, char *out, uint32_t max)
{
    const char *rest = path, *name;
    int idx = parse_drive(path, &rest);
    struct vfs_node *node = (idx >= 0 && mounts[idx].mounted) ? mounts[idx].root
                                                              : (struct vfs_node *)0;
    char typed[VFS_MAX_NAME];
    uint32_t n = 0, len;
    int cut;                     /* a part did not fit: no part of a path is the path */

    while (path + n < rest && n + 1u < max) {
        out[n] = path[n];
        n++;
    }
    cut = path + n < rest;
    while (n + 1u < max && *rest) {
        if (*rest == '\\' || *rest == '/') {
            out[n++] = *rest++;
            continue;
        }
        for (len = 0; rest[len] && rest[len] != '\\' && rest[len] != '/'; len++)
            if (len < VFS_MAX_NAME - 1u)
                typed[len] = rest[len];
        if (len >= VFS_MAX_NAME)
            break;                       /* longer than any name: no such path */
        rest += len;
        typed[len] = '\0';
        node = (node && node->ops && node->ops->finddir && !part_is_dots(typed, len)) ? node->ops->finddir(node, typed)
                                                         : (struct vfs_node *)0;
        for (name = (node && node->name[0]) ? node->name : typed; *name && n + 1u < max; )
            out[n++] = *name++;
        cut = *name != '\0';
    }
    if (*rest || cut) {
        out[0] = '\0';
        return -1;
    }
    out[n] = '\0';
    return 0;
}

/* --- Public API --- */

void vfs_init(void)
{
    uint32_t i;

    for (i = 0; i < VFS_MAX_DRIVES; i++) {
        mounts[i].mounted = 0;
        mounts[i].letter = (char)('A' + i);
        mounts[i].driver = (struct vfs_fs_driver *)0;
        mounts[i].root = (struct vfs_node *)0;
    }

    klog(LOG_INFO, "vfs", "VFS initialized (26 drive letters A:\\ - Z:\\)");
}

int vfs_mount(char drive_letter, struct vfs_fs_driver *driver, struct vfs_node *root_node)
{
    int idx = drive_index(drive_letter);

    if (idx < 0)
        return -1;

    if (mounts[idx].mounted) {
        printk("[WARN] VFS: drive %c:\\ already mounted\n", mounts[idx].letter);
        return -1;
    }

    mounts[idx].mounted = 1;
    mounts[idx].driver = driver;
    mounts[idx].root = root_node;

    /* Set root node properties */
    if (root_node) {
        root_node->type = VFS_DIRECTORY | VFS_MOUNTPOINT;
        root_node->ops = driver->ops;
        /* Only overwrite fs_data if the driver provides its own */
        if (driver->priv_data)
            root_node->fs_data = driver->priv_data;
    }

    klog(LOG_INFO, "vfs", "VFS: mounted \"%s\" at %c:\\",
           driver->name, mounts[idx].letter);

    return 0;
}

int vfs_unmount(char drive_letter)
{
    int idx = drive_index(drive_letter);

    if (idx < 0)
        return -1;

    if (!mounts[idx].mounted)
        return -1;

    mounts[idx].mounted = 0;
    mounts[idx].driver = (struct vfs_fs_driver *)0;
    mounts[idx].root = (struct vfs_node *)0;

    return 0;
}

/* --- Opportunistic locks --- */

int vfs_request_oplock(struct vfs_node *node, uint32_t owner_id, uint8_t level)
{
    if (!node) return -1;

    if (level == VFS_OPLOCK_LEVEL1) {
        /* Exclusive: only if no existing oplock */
        if (node->oplock_level != VFS_OPLOCK_NONE)
            return -1;
        node->oplock_level = VFS_OPLOCK_LEVEL1;
        node->oplock_owner = owner_id;
        return 0;
    }

    if (level == VFS_OPLOCK_LEVEL2) {
        /* Shared: compatible with other Level 2, not with Level 1 */
        if (node->oplock_level == VFS_OPLOCK_LEVEL1)
            return -1;
        node->oplock_level = VFS_OPLOCK_LEVEL2;
        return 0;
    }

    return -1;
}

void vfs_break_oplock(struct vfs_node *node, uint32_t access)
{
    if (!node || node->oplock_level == VFS_OPLOCK_NONE)
        return;

    if (node->oplock_level == VFS_OPLOCK_LEVEL1) {
        if (access & VFS_O_WRITE) {
            /* Write access breaks Level 1 to None */
            klog(LOG_DEBUG, "vfs", "oplock break: L1 -> None (%s)",
                 node->name);
            node->oplock_level = VFS_OPLOCK_NONE;
            node->oplock_owner = 0;
        } else {
            /* Read access breaks Level 1 to Level 2 */
            klog(LOG_DEBUG, "vfs", "oplock break: L1 -> L2 (%s)",
                 node->name);
            node->oplock_level = VFS_OPLOCK_LEVEL2;
            node->oplock_owner = 0;
        }
    } else if (node->oplock_level == VFS_OPLOCK_LEVEL2) {
        if (access & VFS_O_WRITE) {
            /* Write access breaks Level 2 to None */
            klog(LOG_DEBUG, "vfs", "oplock break: L2 -> None (%s)",
                 node->name);
            node->oplock_level = VFS_OPLOCK_NONE;
        }
    }
}

/* --- Byte-range locks --- */

/* Every node's locks: a check and the slot it leads to are one step. */
static spinlock_t s_range_lock = SPINLOCK_INIT;

int vfs_lock_file(struct vfs_node *node, uint32_t owner_id,
                  uint64_t offset, uint64_t length, int exclusive)
{
    vfs_lock_t *slot = (vfs_lock_t *)0;
    uint64_t last = offset + length - 1;   /* a range may end at the last byte there can be */
    uint64_t irqf;
    uint32_t i;
    int ret = -1;

    if (!node || length == 0 || last < offset)
        return -1;

    spin_lock_irqsave(&s_range_lock, &irqf);
    for (i = 0; i < VFS_MAX_LOCKS; i++) {
        vfs_lock_t *l = &node->locks[i];

        if (!l->active) {
            if (!slot)
                slot = l;
        } else if (last >= l->offset && offset <= l->offset + l->length - 1 &&
                   (exclusive || l->exclusive)) {
            ret = STATUS_FILE_LOCK_CONFLICT;
            break;
        }
    }
    if (i == VFS_MAX_LOCKS && slot) {
        slot->offset    = offset;
        slot->length    = length;
        slot->owner_id  = owner_id;
        slot->exclusive = (uint8_t)exclusive;
        slot->active    = 1;
        ret = 0;
    }
    spin_unlock_irqrestore(&s_range_lock, irqf);
    return ret;
}

int vfs_unlock_file(struct vfs_node *node, uint32_t owner_id,
                    uint64_t offset, uint64_t length)
{
    uint64_t irqf;
    uint32_t i;
    int ret = -1;  /* STATUS_RANGE_NOT_LOCKED */

    if (!node)
        return -1;

    spin_lock_irqsave(&s_range_lock, &irqf);
    for (i = 0; i < VFS_MAX_LOCKS; i++) {
        vfs_lock_t *l = &node->locks[i];
        if (l->active && l->owner_id == owner_id &&
            l->offset == offset && l->length == length) {
            l->active = 0;
            ret = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&s_range_lock, irqf);
    return ret;
}

/* --- Share-mode enforcement --- */

/* What an open with `flags` does, in share-mode bits: reading, writing
 * (appending included), and deleting (a DELETE right or delete-on-close). */
static uint32_t vfs_share_access(uint32_t flags)
{
    uint32_t a = flags & (VFS_O_READ | VFS_O_WRITE);

    _Static_assert(VFS_O_READ == VFS_SHARE_READ && VFS_O_WRITE == VFS_SHARE_WRITE,
                   "read and write are the same bits in both");
    if (flags & VFS_O_APPEND)
        a |= VFS_SHARE_WRITE;
    if (flags & (VFS_O_DELETE | VFS_O_DELETE_ON_CLOSE | VFS_O_SUPERSEDE))
        a |= VFS_SHARE_DELETE;
    return a;
}

int vfs_check_sharing(struct vfs_node *node, uint32_t access, uint32_t share)
{
    uint32_t i;
    uint32_t new_access = vfs_share_access(access);
    uint32_t new_share  = share;

    for (i = 0; i < VFS_MAX_HANDLES; i++) {
        vfs_open_handle_t *h = &node->open_handles[i];
        if (!h->active)
            continue;

        /* Check: does the new open conflict with existing handle? */
        if ((new_access & ~h->share_mode) != 0)
            return STATUS_SHARING_VIOLATION;
        /* Check: does the existing handle conflict with new share mode? */
        if ((h->access_mode & ~new_share) != 0)
            return STATUS_SHARING_VIOLATION;
    }

    return 0;
}

/* Returns slot index on success, -1 if no free slot. The slot index is
 * captured by vfs_open so a failed FS-specific open or TRUNC can clear
 * the EXACT slot it created -- a by-access remove would otherwise drop
 * a pre-existing compatible handle's share entry. */
static int vfs_add_handle(struct vfs_node *node, uint32_t access, uint32_t share)
{
    uint32_t i;
    for (i = 0; i < VFS_MAX_HANDLES; i++) {
        if (!node->open_handles[i].active) {
            node->open_handles[i].access_mode = vfs_share_access(access);
            node->open_handles[i].share_mode  = share;
            node->open_handles[i].owned       = 1;
            node->open_handles[i].active      = 1;
            return (int)i;
        }
    }
    return -1;  /* no free handle slots */
}

/* Exact-slot cleanup -- used by vfs_open failure paths where the slot
 * index is known. Avoids the "by-access" matching that could remove a
 * surviving real handle whose access bits collide. */
static void vfs_remove_handle_at(struct vfs_node *node, int idx)
{
    if (idx < 0 || (uint32_t)idx >= VFS_MAX_HANDLES) return;
    node->open_handles[idx].active = 0;
}

/* By-access cleanup -- vfs_close releases its own handle without a
 * stored slot index; the access bits are sufficient there because the
 * close path tears down ONE handle and the per-handle access bits are
 * unique enough in practice. */
static void vfs_remove_handle(struct vfs_node *node, uint32_t access)
{
    uint32_t i;
    /* Remove first matching handle (LIFO-ish) */
    for (i = 0; i < VFS_MAX_HANDLES; i++) {
        if (node->open_handles[i].active && !node->open_handles[i].owned &&
            node->open_handles[i].access_mode == vfs_share_access(access)) {
            node->open_handles[i].active = 0;
            return;
        }
    }
}

#define VFS_OPEN_FAIL(code) do { if (err) *err = (code); return (struct vfs_node *)0; } while (0)

/* open_node's body. *held is the node a driver's create_node made, still
 * holding the reference create_node gave it, which open_node drops once the
 * open has its own or has failed. */
static struct vfs_node *open_node_held(const char *path, uint32_t flags, int listed, int *slot, int *err,
                                       int *created, struct vfs_node **held)
{
    const char *rest;
    int idx;
    int slot_idx = -1;
    struct vfs_node *node;
    /* Extract share mode from upper bits of flags (if provided) */
    uint32_t share = (flags >> 8) & 0x07;  /* bits 10:8 = share mode */

    if (slot)
        *slot = -1;
    if (err)
        *err = 0;
    if (created)
        *created = 0;
    /* Default share mode: share everything (compatible with existing callers);
     * a native open gives its ShareAccess exactly, 0 included. */
    if (share == 0 && !(flags & VFS_O_SHARE_EXACT))
        share = VFS_SHARE_READ | VFS_SHARE_WRITE | VFS_SHARE_DELETE;

    idx = parse_drive(path, &rest);
    if (idx < 0 || !mounts[idx].mounted)
        VFS_OPEN_FAIL(VFS_OPEN_ENOENT);
    if (!parts_fit(rest))
        VFS_OPEN_FAIL(VFS_OPEN_ENOENT);   /* no such path, and none to create: nothing is read */

    /* Walk the path to find the node */
    node = walk_parts(mounts[idx].root, rest, (const char *)0, listed);
    if (node && (flags & VFS_O_CREATE) && (flags & VFS_O_EXCL))
        VFS_OPEN_FAIL(VFS_OPEN_EEXIST);   /* exclusive create: the name exists */
    if (!node) {
        /* VFS_O_CREATE: create the file if it doesn't exist, then re-walk.
         * An open that would fail anyway creates nothing: a new file is a
         * file, so a truncate needs write access. With VFS_O_EXCL a name
         * another creator made first fails here (vfs_create refuses it). */
        if (flags & VFS_O_CREATE) {
            uint8_t type = (flags & VFS_O_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
            const char *name = last_part(rest);
            struct vfs_node *parent = walk_parent(mounts[idx].root, rest, name);
            int crc;

            if ((flags & VFS_O_TRUNC) && !(flags & (VFS_O_WRITE | VFS_O_SUPERSEDE)))
                VFS_OPEN_FAIL(VFS_OPEN_EACCES);
            /* A driver that hands back the node it made: that node is opened,
             * with no second lookup a file renamed into the name could win. */
            if (parent && parent->ops && parent->ops->create_node) {
                node = parent->ops->create_node(parent, name, type, &crc);
                if (node) {
                    *held = node;
                    flags &= ~VFS_O_TRUNC;
                    if (created)
                        *created = 1;
                } else if (crc == -VFS_OPEN_EROFS) {
                    VFS_OPEN_FAIL(VFS_OPEN_EROFS);
                } else if (crc != -VFS_OPEN_EEXIST) {
                    VFS_OPEN_FAIL(VFS_OPEN_EIO);
                } else if (flags & VFS_O_EXCL) {
                    VFS_OPEN_FAIL(VFS_OPEN_EEXIST);
                } else {
                    node = walk_path(mounts[idx].root, rest);
                    if (!node)
                        VFS_OPEN_FAIL(VFS_OPEN_EIO);
                }
                goto found;
            }
            /* The parent already walked, created in by name. */
            crc = (parent && parent->ops && parent->ops->create) ? parent->ops->create(parent, name, type) : -1;
            if (crc == -VFS_OPEN_EROFS)
                VFS_OPEN_FAIL(VFS_OPEN_EROFS);
            node = walk_path(mounts[idx].root, rest);
            if (crc != 0) {
                /* Another creator may have made the name since the walk:
                 * then an exclusive create collides and any other opens
                 * that file; with no name it is the driver's failure. */
                if (!node)
                    VFS_OPEN_FAIL(VFS_OPEN_EIO);
                if (flags & VFS_O_EXCL)
                    VFS_OPEN_FAIL(VFS_OPEN_EEXIST);
            } else if (node) {
                /* New and empty: nothing for a truncate to do, and a driver
                 * must not run an overwrite's checks or replace on it. */
                flags &= ~VFS_O_TRUNC;
                if (created)
                    *created = 1;
            }
        }
        if (!node)
            VFS_OPEN_FAIL(VFS_OPEN_ENOENT);
    }
found:

    /* VFS-level policy: VFS_O_TRUNC on a directory is silently masked
     * BEFORE FS dispatch, so all 3 backends see consistent flags. NTFS
     * still rejects WRITE on directories via its own open hook; FAT32
     * and IXFS no-op on directory opens. */
    if (!(node->type & VFS_FILE) && (flags & VFS_O_TRUNC))
        flags &= ~VFS_O_TRUNC;

    /* VFS_O_TRUNC requires VFS_O_WRITE on FILES, or VFS_O_SUPERSEDE, which
     * replaces the file under the delete reservation instead (truncating a read-only
     * file handle is contradictory). Run AFTER the directory mask so a
     * read-only directory open with a stray TRUNC bit is normalized
     * (TRUNC stripped) rather than rejected. */
    if ((node->type & VFS_FILE) &&
        (flags & VFS_O_TRUNC) && !(flags & (VFS_O_WRITE | VFS_O_SUPERSEDE)))
        VFS_OPEN_FAIL(VFS_OPEN_EACCES);

    /* Oplock break: break existing oplock before share-mode check */
    if (node->type & VFS_FILE)
        vfs_break_oplock(node, flags);

    /* Delete-pending check: a file marked for deletion takes no new open,
     * one asking for delete-on-close included (Windows: STATUS_DELETE_PENDING). */
    if (node->delete_on_close || node->delete_disposition)
        VFS_OPEN_FAIL(VFS_OPEN_EDELETE);
    /* The object type the open asked for, then a file-replacing open of a
     * directory (a collision), all before the driver's open policy (a
     * read-only volume) is consulted. */
    if ((flags & VFS_O_DIRECTORY) && !(node->type & VFS_DIRECTORY))
        VFS_OPEN_FAIL(VFS_OPEN_ENOTDIR);
    if ((flags & VFS_O_NOTDIR) && (node->type & VFS_DIRECTORY))
        VFS_OPEN_FAIL(VFS_OPEN_EISDIR);
    if ((flags & VFS_O_NONDIR) && !(node->type & VFS_FILE))
        VFS_OPEN_FAIL(VFS_OPEN_EEXIST);

    /* The node exists now (found, or just created): the driver is asked to
     * open it, never to create it, so a read-only volume opens an existing
     * file for FILE_OPEN_IF. */
    flags &= ~(VFS_O_CREATE | VFS_O_EXCL);

    /* Share-mode check: only for files, not directories */
    if ((node->type & VFS_FILE) && node->ref_count > 0) {
        if (vfs_check_sharing(node, flags, share) != 0)
            VFS_OPEN_FAIL(VFS_OPEN_ESHARE);
    }

    /* Track this open handle. Capture the exact slot index so failure
     * paths below clear the slot they created -- by-access remove can
     * delete a pre-existing compatible handle's share entry. */
    if (node->type & VFS_FILE) {
        slot_idx = vfs_add_handle(node, flags, share);
        if (slot_idx < 0)
            VFS_OPEN_FAIL(VFS_OPEN_ENOSLOT);
    }

    /* Call the FS-specific open if available. Nothing is truncated or
     * marked here: that is vfs_commit_open's, once the opener can keep what
     * it opened. */
    if (node->ops && node->ops->open) {
        int orc = node->ops->open(node, flags);

        if (orc != 0) {
            vfs_remove_handle_at(node, slot_idx);
            VFS_OPEN_FAIL(orc == -VFS_OPEN_EROFS   ? VFS_OPEN_EROFS
                          : orc == -VFS_OPEN_EACCES ? VFS_OPEN_EACCES
                                                    : VFS_OPEN_EIO);
        }
    }

    node->ref_count++;
    if (slot)
        *slot = slot_idx;
    return node;
}

/* vfs_open_node; `listed`: every part of the path has to be the name its entry goes by. */
static struct vfs_node *open_node(const char *path, uint32_t flags, int listed, int *slot, int *err,
                                  int *created)
{
    struct vfs_node *held = (struct vfs_node *)0;
    struct vfs_node *node = open_node_held(path, flags, listed, slot, err, created, &held);

    if (held && held->ref_count > 0)
        held->ref_count--;
    return node;
}

struct vfs_node *vfs_open_node(const char *path, uint32_t flags, int *slot, int *err, int *created)
{
    return open_node(path, flags, 0, slot, err, created);
}

#undef VFS_OPEN_FAIL

static int vfs_write_lock(struct vfs_node *node);
static void vfs_write_unlock(struct vfs_node *node, int held);

int vfs_commit_open(struct vfs_node *node, int slot, uint32_t flags)
{
    if (!node)
        return -1;
    /* VFS_O_TRUNC truncates a file to zero (directories never get here with
     * it: vfs_open_node masks it); a truncate the driver refuses fails. */
    if ((flags & VFS_O_TRUNC) && (node->type & VFS_FILE)) {
        /* A native overwrite or supersede is the driver's one step: its
         * attribute check, the cut and the new attributes together. */
        if ((flags & VFS_O_NTATTRS) && node->ops && node->ops->replace) {
            int held = vfs_write_lock(node);
            int rc = node->ops->replace(node, vfs_open_attrs(flags));

            if (rc == 0)
                node->size = 0;
            vfs_write_unlock(node, held);
            if (rc != 0)
                return rc == -VFS_OPEN_EACCES ? -VFS_OPEN_EACCES : -1;
        } else if (vfs_truncate_node(node, 0) != 0) {
            return -1;
        }
    }
    /* A supersede reserved delete only to replace the file: once replaced,
     * its slot keeps the access the handle has (delete only if asked). */
    if ((flags & VFS_O_SUPERSEDE) && slot >= 0 && slot < VFS_MAX_HANDLES && node->open_handles[slot].active)
        node->open_handles[slot].access_mode = vfs_share_access(flags & ~VFS_O_SUPERSEDE);
    /* Delete-pending from here on: new opens without delete-on-close are
     * refused, and the last handle's close unlinks the file. */
    if (flags & VFS_O_DELETE_ON_CLOSE)
        node->delete_on_close = 1;
    return 0;
}

static struct vfs_node *open_raw(const char *path, uint32_t flags, int listed)
{
    int slot;
    int created;
    struct vfs_node *node = open_node(path, flags, listed, &slot, (int *)0, &created);

    if (!node)
        return (struct vfs_node *)0;
    if (created)
        flags &= ~VFS_O_TRUNC;   /* the file this open made is empty */
    if (vfs_commit_open(node, slot, flags) != 0) {
        (void)vfs_close_slot(node, slot);
        return (struct vfs_node *)0;
    }
    flags &= ~VFS_O_SUPERSEDE;   /* as its slot now records it */
    /* A raw opener keeps no slot: vfs_close finds its entry by access. */
    if (slot >= 0)
        node->open_handles[slot].owned = 0;
    node->flags = flags;
    return node;
}

struct vfs_node *vfs_open(const char *path, uint32_t flags)
{
    return open_raw(path, flags, 0);
}

struct vfs_node *vfs_open_listed(const char *path)
{
    return path ? open_raw(path, VFS_O_READ, 1) : (struct vfs_node *)0;
}

int vfs_flush(struct vfs_node *node)
{
    if (!node)
        return -1;
    if (!node->ops || !node->ops->flush)
        return 0;   /* no cache to flush -- write-through filesystem */
    return node->ops->flush(node);
}

/* Release one open: its handle entry (none for a directory or slot < 0),
 * the unlink a pending delete owes on the last close, the driver's close,
 * then the reference. The node is held until the driver's close has run,
 * so the driver keeps the node and its directory (FAT32 frees a slot only
 * once no held node is it or names it) through the unlink and the close. */
static int vfs_release(struct vfs_node *node)
{
    int rc = 0, urc = 0;

    /* A delete the driver refuses leaves the file, as on Windows: the last
     * open is gone, so nothing is pending any more, and the close fails. */
    if ((node->delete_on_close || node->delete_disposition) && node->ref_count <= 1) {
        /* A directory goes through its parent's rmdir (empty only), a file
         * through unlink: FAT32's unlink refuses a directory. A driver that can
         * deletes by node, so it knows this close from any other delete. */
        const struct vfs_ops *pops = node->parent ? node->parent->ops : (const struct vfs_ops *)0;
        int (*del)(struct vfs_node *, const char *) =
            !pops ? 0 : (node->type & VFS_DIRECTORY) ? pops->rmdir : pops->unlink;

        int deleted = (node->ops && node->ops->delete_open) ? node->ops->delete_open(node)
                      : del ? del(node->parent, node->name) : -1;

        if (deleted != 0) {
            urc = -1;
            klog(LOG_WARN, "vfs", "delete on close of '%s' failed; the file stays", node->name);
        }
        node->delete_on_close = 0;
        node->delete_disposition = 0;
    }
    if (node->ops && node->ops->close)
        rc = node->ops->close(node);
    if (node->ref_count > 0)
        node->ref_count--;
    return urc != 0 ? urc : rc;
}

int vfs_close_slot(struct vfs_node *node, int slot)
{
    if (!node)
        return -1;
    if (node->type & VFS_FILE)
        vfs_remove_handle_at(node, slot);
    return vfs_release(node);
}

int vfs_close(struct vfs_node *node)
{
    if (!node)
        return -1;
    /* No slot is known here: an entry with the node's last open access. */
    if (node->type & VFS_FILE)
        vfs_remove_handle(node, node->flags);
    return vfs_release(node);
}

int vfs_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer)
{
    if (!node || !node->ops || !node->ops->read)
        return -1;

    return node->ops->read(node, offset, size, buffer);
}

int vfs_read_quiet(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer)
{
    if (node && node->ops && node->ops->read_quiet)
        return node->ops->read_quiet(node, offset, size, buffer);
    return vfs_read(node, offset, size, buffer);
}

/* The node's write_lock. A panic writes its dump with the scheduler stopped
 * and may have interrupted the holder, so it writes without the lock. */
static int vfs_write_lock(struct vfs_node *node)
{
    if (panic_in_progress())
        return 0;
    mutex_lock(&node->write_lock);
    return 1;
}

static void vfs_write_unlock(struct vfs_node *node, int held)
{
    if (held)
        mutex_unlock(&node->write_lock);
}

int vfs_write(struct vfs_node *node, uint32_t offset, uint32_t size, const uint8_t *buffer)
{
    int held, rc;

    if (!node || !node->ops || !node->ops->write)
        return -1;

    held = vfs_write_lock(node);
    rc = node->ops->write(node, offset, size, buffer);
    vfs_write_unlock(node, held);
    return rc;
}

int vfs_append(struct vfs_node *node, uint32_t size, const uint8_t *buffer,
               uint64_t *offset_out)
{
    uint64_t pos;
    int held, rc;

    if (!node || !node->ops || !node->ops->write || !offset_out)
        return -1;

    held = vfs_write_lock(node);
    pos = node->size;
    if (!vfs_offset_ok(pos))
        rc = VFS_APPEND_TOO_FAR;
    else
        rc = node->ops->write(node, (uint32_t)pos, size, buffer);
    vfs_write_unlock(node, held);
    if (rc >= 0)
        *offset_out = pos;
    return rc;
}

int vfs_write_begin(struct vfs_node *node)
{
    return node ? vfs_write_lock(node) : 0;
}

int vfs_write_held(struct vfs_node *node, uint32_t offset, uint32_t size,
                   const uint8_t *buffer)
{
    if (!node || !node->ops || !node->ops->write)
        return -1;
    return node->ops->write(node, offset, size, buffer);
}

void vfs_write_end(struct vfs_node *node, int held)
{
    if (node)
        vfs_write_unlock(node, held);
}

int vfs_truncate_node(struct vfs_node *node, uint64_t new_size)
{
    int held, rc;

    if (!node || !node->ops || !node->ops->truncate)
        return -1;
    held = vfs_write_lock(node);
    rc = node->ops->truncate(node, new_size);
    /* The size is published under the same lock as the cut: set after the
     * unlock, a write that extended the file in between would be lost and
     * the next append would land on top of it. */
    if (rc == 0)
        node->size = new_size;
    vfs_write_unlock(node, held);
    return rc ? -1 : 0;
}

int vfs_readdir_entry(struct vfs_node *dir_node, uint32_t index, struct vfs_dirent *out)
{
    if (!dir_node || !out || !(dir_node->type & VFS_DIRECTORY) ||
        !dir_node->ops || !dir_node->ops->readdir_entry)
        return VFS_DIR_ERROR;
    out->has_stat = 0;
    out->no_file = 0;
    out->short_name[0] = '\0';
    return dir_node->ops->readdir_entry(dir_node, index, out);
}

/* What `dir`'s listing says of `name`, by its long or its 8.3 spelling. */
static int dir_lists(struct vfs_node *dir, const char *name)
{
    struct vfs_dirent de;
    uint32_t i;
    int rc;

    if (dir->ops && dir->ops->name_state)
        return dir->ops->name_state(dir, name);
    for (i = 0; (rc = vfs_readdir_entry(dir, i, &de)) == VFS_DIR_ENTRY; i++)
        if (names_equal(de.name, name) || (de.short_name[0] && names_equal(de.short_name, name)))
            return de.no_file ? VFS_NAME_ABSENT : VFS_NAME_PRESENT;
    return rc == VFS_DIR_END ? VFS_NAME_ABSENT : VFS_NAME_UNKNOWN;
}

int vfs_name_state(const char *path)
{
    struct vfs_node *dir, *next;
    char part[VFS_MAX_NAME];
    const char *p;
    uint32_t n;
    int idx, listed;

    if (!path)
        return VFS_NAME_UNKNOWN;
    idx = parse_drive(path, &p);
    if (idx < 0 || !mounts[idx].mounted || !mounts[idx].root)
        return VFS_NAME_UNKNOWN;
    if (!parts_fit(p))
        return VFS_NAME_ABSENT;         /* longer than any name is */
    dir = mounts[idx].root;
    for (;;) {
        while (*p == '\\' || *p == '/')
            p++;
        if (*p == '\0')
            return VFS_NAME_PRESENT;
        for (n = 0; *p != '\0' && *p != '\\' && *p != '/'; p++)
            part[n++] = *p;
        part[n] = '\0';
        if (!(dir->type & VFS_DIRECTORY))
            return VFS_NAME_ABSENT;     /* nothing is inside a file */
        if (*p == '\0' && dir->ops && dir->ops->name_state)
            return dir->ops->name_state(dir, part);
        next = (dir->ops && dir->ops->finddir) ? dir->ops->finddir(dir, part) : (struct vfs_node *)0;
        if (!next) {
            listed = dir_lists(dir, part);
            /* Listed, yet not opened: what is below it was never seen. */
            return (listed == VFS_NAME_PRESENT && *p != '\0') ? VFS_NAME_UNKNOWN : listed;
        }
        dir = next;
    }
}

int vfs_node_name(struct vfs_node *node, char *out, uint32_t cap)
{
    uint32_t i;

    if (!node || !out || cap == 0)
        return -1;
    /* A volume's root is named "\\", as Windows names it, whatever spelling
     * its driver gave the node (FAT32 initialises "A:\\" before the volume
     * has a letter): the mount, not the driver, decides where it is. */
    if (node->type & VFS_MOUNTPOINT) {
        if (cap < 2)
            return -1;
        out[0] = '\\';
        out[1] = '\0';
        return 0;
    }
    if (node->ops && node->ops->name)
        return node->ops->name(node, out, cap);
    for (i = 0; i < VFS_MAX_NAME && node->name[i]; i++) {
        if (i + 1 >= cap)
            return -1;
        out[i] = node->name[i];
    }
    out[i] = '\0';
    return 0;
}

int vfs_volume_label(struct vfs_node *node, char *out, uint32_t cap)
{
    if (!node || !out || cap == 0)
        return -1;
    out[0] = '\0';
    if (node->ops && node->ops->volume_label)
        return node->ops->volume_label(node, out, cap);
    return 0;
}

int vfs_volume_info(struct vfs_node *node, struct vfs_volume_info *out, uint32_t want)
{
    if (!out)
        return -1;
    *out = (struct vfs_volume_info){0};
    if (!node)
        return -1;
    if (!node->ops || !node->ops->volume_info)
        return VFS_VOLINFO_UNSUPPORTED;
    return node->ops->volume_info(node, out, want) == 0 ? 0 : -1;
}

struct vfs_node *vfs_finddir(struct vfs_node *dir_node, const char *name)
{
    if (!dir_node || !(dir_node->type & VFS_DIRECTORY))
        return (struct vfs_node *)0;

    if (!dir_node->ops || !dir_node->ops->finddir || !name || !parts_fit(name))
        return (struct vfs_node *)0;

    return dir_node->ops->finddir(dir_node, name);
}

int vfs_create(const char *path, uint8_t type)
{
    const char *rest;
    int idx;
    struct vfs_node *parent;
    const char *name;

    idx = parse_drive(path, &rest);
    if (idx < 0 || !mounts[idx].mounted)
        return -1;

    name = last_part(rest);
    parent = walk_parent(mounts[idx].root, rest, name);

    if (!parent || !parent->ops || !parent->ops->create)
        return -1;

    return parent->ops->create(parent, name, type);

    (void)str_eq;
    (void)str_len;
}

int vfs_unlink(const char *path)
{
    const char *rest;
    int idx;
    struct vfs_node *parent;
    const char *name;

    idx = parse_drive(path, &rest);
    if (idx < 0 || !mounts[idx].mounted)
        return -1;

    name = last_part(rest);
    parent = walk_parent(mounts[idx].root, rest, name);

    if (!parent || !parent->ops || !parent->ops->unlink)
        return -1;

    /* Prevent deletion of open files */
    if (parent->ops->finddir) {
        struct vfs_node *target = parent->ops->finddir(parent, name);
        if (target && target->ref_count > 0)
            return -1;  /* file is still open */

        /* The finddir above can rebuild the filesystem's directory node
         * cache with THIS directory's children, clobbering the slot that
         * backs `parent` (FAT32 per-volume dir_files cache) -- its
         * fs_data would then describe a child and the unlink would scan
         * the wrong cluster. Re-resolve parent before dispatching. */
        parent = walk_parent(mounts[idx].root, rest, name);
        if (!parent || !parent->ops || !parent->ops->unlink)
            return -1;
    }

    return parent->ops->unlink(parent, name);
}

/* Delete `name` in `dir`; `listed`: only an entry that goes by just that name. */
static int unlink_one(struct vfs_node *dir, const char *name, int listed)
{
    const char *p;

    if (!dir || !name || !name[0] || !(dir->type & VFS_DIRECTORY) || !dir->ops ||
        !dir->ops->unlink || !dir->ops->finddir || !parts_fit(name))
        return -1;
    for (p = name; *p; p++)
        if (*p == '\\' || *p == '/')
            return -1;   /* a name in this directory, not a path */
    {
        struct vfs_node *target = dir->ops->finddir(dir, name);

        if (target && target->ref_count > 0)
            return -1;   /* file is still open */
        if (listed && (!target || !str_eq(target->name, name)))
            return -1;
    }
    return dir->ops->unlink(dir, name);
}

int vfs_unlink_in(struct vfs_node *dir, const char *name)
{
    return unlink_one(dir, name, 0);
}

int vfs_mkdir_listed(const char *path)
{
    struct vfs_node *n = vfs_open_listed(path);
    struct vfs_dirent first;
    int rc;

    if (!n && path && vfs_create(path, VFS_DIRECTORY) == 0)
        n = vfs_open_listed(path);
    if (!n)
        return -1;
    /* A damaged entry can open and hold nothing: it has to list, if only as empty. */
    rc = (n->type & VFS_DIRECTORY) && vfs_readdir_entry(n, 0u, &first) != VFS_DIR_ERROR ? 0 : -1;
    vfs_close(n);
    return rc;
}

int vfs_unlink_listed(struct vfs_node *dir, const char *name)
{
    return unlink_one(dir, name, 1);
}

int vfs_rename(const char *old_path, const char *new_path)
{
    return vfs_rename_ex(old_path, new_path, 0);
}

/* A rotation moves published data, so it is never a replace: a replace removes
 * its source before it switches the target (the contract for publishing a
 * temporary file), and a crash between the two loses the source. The older
 * copy goes first; the rename then takes a free name, whose new entries reach
 * the device before the old ones go, so a crash leaves the data under one name
 * or both, never none. */
static int vfs_rotate_present(const char *path, const char *rotated)
{
    (void)vfs_unlink(rotated);
    return vfs_rename(path, rotated);
}

int vfs_rotate(const char *path, const char *rotated)
{
    struct vfs_stat st;

    if (vfs_stat(path, &st) != 0)
        return -1;           /* nothing to rotate: the older copy stays */
    return vfs_rotate_present(path, rotated);
}

/* The size only decides the rotation; the record goes to the end of whatever file
 * the open finds, chosen under the node's write lock (vfs_append), so a stat that
 * fails or is stale cannot place it over the head of an existing log. */
int vfs_append_record(const char *path, const char *rotated, uint64_t rotate_bytes,
                      const uint8_t *rec, uint32_t len)
{
    struct vfs_stat st;
    struct vfs_node *f;
    uint64_t at = 0;
    int wr;

    if (!path || !rec || len == 0)
        return -1;
    if (rotated && vfs_stat(path, &st) == 0 && st.size + (uint64_t)len > rotate_bytes &&
        vfs_rotate_present(path, rotated) != 0)
        klog(LOG_WARN, "vfs", "%s: rotation failed; appending past the limit", path);
    f = vfs_open(path, VFS_O_WRITE | VFS_O_CREATE);
    if (!f)
        return -1;
    wr = vfs_append(f, len, rec, &at);
    vfs_close(f);
    return wr;
}

int vfs_rename_ex(const char *old_path, const char *new_path, uint32_t flags)
{
    const char *old_rest, *new_rest;
    int old_idx, new_idx;
    struct vfs_node *old_parent, *new_parent;
    const char *old_name, *new_name;

    /* Both paths must be on the same drive */
    old_idx = parse_drive(old_path, &old_rest);
    new_idx = parse_drive(new_path, &new_rest);
    if (old_idx < 0 || new_idx < 0 || old_idx != new_idx)
        return -1;
    if (!mounts[old_idx].mounted || !parts_fit(old_rest) || !parts_fit(new_rest))
        return -1;

    old_name = last_part(old_rest);
    old_parent = walk_parent(mounts[old_idx].root, old_rest, old_name);

    new_name = last_part(new_rest);
    new_parent = walk_parent(mounts[new_idx].root, new_rest, new_name);

    if (!old_parent || !new_parent)
        return -1;

    /* Both must be in the same directory (cross-directory rename not yet supported) */
    if (old_parent != new_parent)
        return -1;

    if (!old_parent->ops || !old_parent->ops->rename)
        return -1;

    if ((flags & VFS_RENAME_REPLACE_EXISTING) && new_parent->ops->finddir) {
        struct vfs_node *dst = new_parent->ops->finddir(new_parent, new_name);
        if (dst && dst->ref_count > 0)
            return -1;

        /* Same hazard as vfs_unlink: the finddir above can rebuild the
         * filesystem's directory node cache with THIS directory's
         * children, clobbering the slot backing the parent -- the rename
         * would then target the wrong cluster. Re-resolve before
         * dispatching (the new path's parent is the old one's, by the
         * same-directory check above). */
        old_parent = walk_parent(mounts[new_idx].root, new_rest, new_name);
        if (!old_parent || !old_parent->ops || !old_parent->ops->rename)
            return -1;
    }

    return old_parent->ops->rename(old_parent, old_name, new_name, flags);
}

int vfs_stat(const char *path, struct vfs_stat *st)
{
    const char *rest;
    int idx;
    struct vfs_node *node;

    if (!path || !st)
        return -1;

    idx = parse_drive(path, &rest);
    if (idx < 0 || !mounts[idx].mounted)
        return -1;

    node = walk_path(mounts[idx].root, rest);
    if (!node)
        return -1;

    /* Call FS-specific stat if available */
    if (node->ops && node->ops->stat)
        return node->ops->stat(node, st);

    /* Fallback: populate from node fields */
    st->size   = node->size;
    st->type   = node->type;
    st->ctime  = 0;
    st->mtime  = 0;
    st->atime  = 0;
    st->blocks = 0;
    return 0;
}

int vfs_truncate(const char *path, uint64_t new_size)
{
    const char *rest;
    int idx;
    struct vfs_node *node;

    if (!path)
        return -1;

    idx = parse_drive(path, &rest);
    if (idx < 0 || !mounts[idx].mounted)
        return -1;

    node = walk_path(mounts[idx].root, rest);
    if (!node)
        return -1;

    /* Can only truncate files, not directories */
    if (node->type & VFS_DIRECTORY)
        return -1;

    return vfs_truncate_node(node, new_size);
}

struct vfs_node *vfs_get_drive_root(char drive_letter)
{
    int idx = drive_index(drive_letter);

    if (idx < 0 || !mounts[idx].mounted)
        return (struct vfs_node *)0;

    return mounts[idx].root;
}

int vfs_is_mounted(char drive_letter)
{
    int idx = drive_index(drive_letter);

    if (idx < 0)
        return 0;

    return mounts[idx].mounted;
}

/* Bounded strlen for a fixed-size name field.  Returns length up to max,
 * or max if no NUL found within [0, max). */
static uint32_t vfs_name_len_bounded(const char *name, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max; i++) {
        if (name[i] == '\0') return i;
    }
    return max;
}

/* Walk parent pointers to find the drive letter; detects cycles by depth
 * limit and by confirming the terminal node has NULL parent.
 * Returns the letter or '\0' on failure. */
static char vfs_find_drive_letter(const struct vfs_node *node)
{
    const struct vfs_node *cur = node;
    int depth = 0;

    /* Walk to root; bail on cycle (depth exceeded before finding NULL parent) */
    while (cur && cur->parent && depth < 64) {
        cur = cur->parent;
        depth++;
    }

    /* If we hit the depth limit without reaching a root, treat as failure
     * (cycle in parent chain). */
    if (!cur || cur->parent)
        return '\0';

    /* Match root node against mount table */
    {
        int i;
        for (i = 0; i < 26; i++) {
            if (mounts[i].mounted && mounts[i].root == cur)
                return (char)('A' + i);
        }
    }
    return '\0';
}

uint32_t vfs_get_path_from_node(const struct vfs_node *node,
                                char *buf, uint32_t buf_size)
{
    const struct vfs_node *chain[64];
    int depth = 0;
    const struct vfs_node *cur;
    char drive;
    uint32_t pos;
    int i;

    if (!node || !buf || buf_size < 4)
        return 0;

    /* Collect chain from node up to (but not including) root */
    cur = node;
    while (cur && cur->parent && depth < 64) {
        chain[depth++] = cur;
        cur = cur->parent;
    }

    /* Reject cycles: if depth limit was reached before hitting root, fail */
    if (depth == 64 && cur && cur->parent)
        return 0;

    /* cur is the root node; find its drive letter */
    drive = vfs_find_drive_letter(node);
    if (drive == '\0')
        return 0;

    /* Write "X:" prefix */
    pos = 0;
    buf[pos++] = drive;
    buf[pos++] = ':';

    /* Walk chain in reverse (root-to-leaf), appending "\name" each step.
     * Use bounded strlen (VFS_MAX_NAME) to guard against unterminated
     * names; subtraction-form bound check avoids uint32_t overflow. */
    for (i = depth - 1; i >= 0; i--) {
        uint32_t name_len = vfs_name_len_bounded(chain[i]->name, VFS_MAX_NAME);
        uint32_t j;

        /* Need: '\\' + name_len + NUL.  Use subtraction form to avoid overflow. */
        if (name_len >= buf_size || pos >= buf_size ||
            (buf_size - pos) < (name_len + 2))
            return 0;

        buf[pos++] = '\\';
        for (j = 0; j < name_len; j++)
            buf[pos++] = chain[i]->name[j];
    }

    buf[pos] = '\0';
    return pos;
}

/* --- Win32 feature-spoofing stubs --- */

int vfs_query_streams(struct vfs_node *node, char *stream_name, uint32_t name_max,
                      uint64_t *stream_size)
{
    /* Every file has exactly one stream: the default ::$DATA */
    if (stream_name && name_max > 7)
        str_copy(stream_name, "::$DATA", name_max);
    if (stream_size)
        *stream_size = node ? node->size : 0;
    return 1;  /* 1 stream */
}

const void *vfs_query_security(struct vfs_node *node, uint32_t *out_size)
{
    (void)node;
    /* Return the default SD: SY+BA=Full, WD=ReadControl */
    if (out_size)
        *out_size = SeGetDefaultSDSize(SE_SD_TYPE_DEFAULT);
    return SeCreateDefaultSD(SE_SD_TYPE_DEFAULT);
}

int vfs_query_reparse(struct vfs_node *node)
{
    (void)node;
    /* No filesystem currently supports reparse points */
    return STATUS_NOT_SUPPORTED;
}
