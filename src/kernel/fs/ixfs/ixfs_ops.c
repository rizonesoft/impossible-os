/* ============================================================================
 * ixfs_ops.c -- VFS file and directory operations
 *
 * Reached through ixfs_file_ops and ixfs_dir_ops, the tables, never by name:
 * tested-by: test_ixfs.c
 * ============================================================================ */

#include "ixfs_internal.h"
#include "libc/string.h"

/* --- VFS file operations --- */

static int ixfs_file_open(struct vfs_node *node, uint32_t flags)
{
    struct ixfs_vnode *v = node ? (struct ixfs_vnode *)node->fs_data : (struct ixfs_vnode *)0;

    /* A read-only volume (an old format, a device with no write path, an
     * unreadable snapshot or checksum table) refuses every changing open. */
    if (v && v->vol && v->vol->read_only &&
        (flags & (VFS_O_WRITE | VFS_O_APPEND | VFS_O_TRUNC | VFS_O_SUPERSEDE | VFS_O_DELETE |
                  VFS_O_DELETE_ON_CLOSE)))
        return -VFS_OPEN_EROFS;
    return 0;
}

static int ixfs_file_close(struct vfs_node *node)
{
    (void)node;
    return 0;
}

/* Note that V was read, as Linux's relatime does: only when it changed since it was last read or
 * the last note is a day old, so a read is not a write each time. */
static void ixfs_note_read(struct ixfs_volume *vol, struct ixfs_vnode *v)
{
    const uint32_t now = ixfs_now(), at = v->inode.i_atime, mt = v->inode.i_mtime;
    struct ixfs_inode staged;

    /* No clock (0) notes nothing, and a note only ever moves the time on: a write time in the
     * future is no change since the last read until the clock reaches it. */
    if (vol->read_only || now <= at ||
        (now - at < IXFS_ATIME_INTERVAL && !(at < mt && mt <= now)))
        return;
    if (ixfs_op_begin(vol, 1, 0) != 0)
        return;
    staged = v->inode;              /* the cached inode changes only with the volume's */
    staged.i_atime = now;
    if (ixfs_op_end(vol, ixfs_write_inode(vol, v->ino, &staged) == 0) == 0)
        v->inode.i_atime = now;
}

static int ixfs_file_read(struct vfs_node *node, uint32_t offset,
                          uint32_t size, uint8_t *buffer, int note)
{
    struct ixfs_vnode *v = (struct ixfs_vnode *)node->fs_data;
    struct ixfs_volume *vol = v->vol;
    uint32_t bytes_read = 0;
    uint32_t blk_index, blk_offset;
    uint8_t *data_buf;

    if (!v || offset >= v->inode.i_size)
        return 0;

    if (size > v->inode.i_size - offset)
        size = v->inode.i_size - offset;

    /* Inline fast path: data is stored directly in i_extents[] */
    if (v->inode.i_extent_flags & IXFS_INLINE) {
        if (v->inode.i_size > IXFS_INLINE_MAX)
            return -1;   /* malformed inline inode: never read past i_extents */
        const uint8_t *src = (const uint8_t *)v->inode.i_extents;
        uint32_t i;
        for (i = 0; i < size; i++)
            buffer[i] = src[offset + i];
        if (note)
            ixfs_note_read(vol, v);
        return (int)size;
    }

    data_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!data_buf) return -1;

    blk_index = offset / IXFS_BLOCK_SIZE;
    blk_offset = offset % IXFS_BLOCK_SIZE;

    while (bytes_read < size) {
        uint32_t disk_block = ixfs_get_block(vol, &v->inode, blk_index);
        uint32_t to_read;
        uint32_t i;

        if (disk_block == 0) {
            /* Sparse hole: return zeroes without disk I/O */
            uint32_t to_read = IXFS_BLOCK_SIZE - blk_offset;
            if (to_read > size - bytes_read)
                to_read = size - bytes_read;
            for (i = 0; i < to_read; i++)
                buffer[bytes_read + i] = 0;
            bytes_read += to_read;
            blk_offset = 0;
            blk_index++;
            continue;
        }

        if (ixfs_read_block(vol, disk_block, data_buf) != 0) {
            /* A block inside the file that cannot be read is an error, never
             * the end of the file: the bytes before it are returned, and a
             * read that starts at it fails. */
            if (bytes_read == 0) {
                kfree(data_buf);
                return -1;
            }
            break;
        }

        to_read = IXFS_BLOCK_SIZE - blk_offset;
        if (to_read > size - bytes_read)
            to_read = size - bytes_read;

        for (i = 0; i < to_read; i++)
            buffer[bytes_read + i] = data_buf[blk_offset + i];

        bytes_read += to_read;
        blk_offset = 0;
        blk_index++;
    }

    kfree(data_buf);

    if (bytes_read > 0 && note)
        ixfs_note_read(vol, v);

    return (int)bytes_read;
}

/* Move an inline file's bytes into a first data block. The promoted inode
 * is built in a copy and published to the vnode only when every step
 * succeeded, so a failure leaves the file inline and unchanged. The caller
 * then writes through the ordinary extent path, which handles any offset,
 * and writes the inode; a failure of the operation gives the block back. */
static int ixfs_promote_inline(struct ixfs_volume *vol, struct ixfs_vnode *v, struct ixfs_inode *out)
{
    struct ixfs_inode next = v->inode;
    uint8_t saved[IXFS_INLINE_MAX];
    uint32_t old_size = v->inode.i_size;
    uint32_t disk_block, i;
    uint8_t *buf;

    if (old_size > IXFS_INLINE_MAX)
        return -1;   /* malformed inline inode */
    for (i = 0; i < IXFS_INLINE_MAX; i++)
        saved[i] = (i < old_size) ? ((const uint8_t *)v->inode.i_extents)[i] : 0;

    next.i_extent_flags &= (uint8_t)~IXFS_INLINE;
    next.i_extent_count = 0;
    next.i_blocks = 0;
    for (i = 0; i < IXFS_INLINE_MAX; i++)
        ((uint8_t *)next.i_extents)[i] = 0;
    if (old_size == 0) {
        *out = next;
        return 0;
    }

    disk_block = ixfs_add_block_to_extent(vol, &next);
    if (disk_block == 0)
        return -1;
    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf)
        return -1;
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = (i < old_size) ? saved[i] : 0;
    if (ixfs_write_block(vol, disk_block, buf) != 0) {
        kfree(buf);
        return -1;
    }
    kfree(buf);
    next.i_size = old_size;
    *out = next;
    return 0;
}

static int ixfs_zero_past_eof(struct ixfs_volume *vol, struct ixfs_vnode *v);

/* One part of a write, inside an operation of its own: the bytes written,
 * fewer than asked when the volume filled up, or -1 with the vnode as it was.
 * The operation then drops every block written and gives back every one taken. */
static int ixfs_write_part(struct vfs_node *node, uint32_t offset,
                           uint32_t size, uint32_t more, const uint8_t *buffer)
{
    struct ixfs_vnode *v = (struct ixfs_vnode *)node->fs_data;
    struct ixfs_volume *vol = v->vol;
    uint32_t bytes_written = 0;
    uint32_t blk_index, blk_offset;

    uint8_t *data_buf;
    const struct ixfs_inode prior = v->inode;

    /* Inline path: data fits entirely within the 48-byte extent area */
    if (v->inode.i_extent_flags & IXFS_INLINE) {
        uint64_t end = (uint64_t)offset + size;

        if (v->inode.i_size > IXFS_INLINE_MAX)
            return -1;   /* malformed inline inode */
        if (end <= IXFS_INLINE_MAX) {
            uint8_t *dst = (uint8_t *)v->inode.i_extents;
            uint32_t i;

            for (i = v->inode.i_size; i < offset; i++)
                dst[i] = 0;   /* a gap before the write reads as zeros */
            for (i = 0; i < size; i++)
                dst[offset + i] = buffer[i];
            if (end > v->inode.i_size)
                v->inode.i_size = (uint32_t)end;
            v->inode.i_mtime = ixfs_now();
            v->inode.i_atime = v->inode.i_mtime;
            if (ixfs_write_inode(vol, v->ino, &v->inode) != 0) {
                v->inode = prior;
                return -1;
            }
            v->node.size = v->inode.i_size;
            return (int)size;
        }

        /* Past inline capacity: move the existing bytes into a block, then
         * write through the extent path below, at any offset. */
        if (ixfs_promote_inline(vol, v, &v->inode) != 0)
            return -1;
    }

    /* A write past EOF first clears the stale bytes past the old EOF. */
    data_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!data_buf || ((uint64_t)offset > v->inode.i_size && ixfs_zero_past_eof(vol, v) != 0))
        goto fail;

    blk_index = offset / IXFS_BLOCK_SIZE;
    blk_offset = offset % IXFS_BLOCK_SIZE;

    while (bytes_written < size) {
        uint32_t disk_block = ixfs_get_block(vol, &v->inode, blk_index);
        uint32_t to_write;
        uint32_t i;
        int fresh = 0;

        if (disk_block == 0) {
            /* Unmapped or a hole: a fresh zero-filled block, mapped at this
             * logical index only once its bytes are in the cache, so a
             * failed write never leaves the file reading a block's previous
             * contents. */
            disk_block = ixfs_alloc_block_after(vol, blk_index ? ixfs_get_block(vol, &v->inode, blk_index - 1u) : 0,
                                                (uint32_t)(((uint64_t)size - bytes_written + more + blk_offset +
                                                            IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE));
            if (disk_block == 0)
                break;
            for (i = 0; i < IXFS_BLOCK_SIZE; i++)
                data_buf[i] = 0;
            fresh = 1;
        } else {
            /* CoW: a block a snapshot shares is copied first; a failed copy
             * fails the write rather than writing the shared block. */
            disk_block = ixfs_cow_block(vol, &v->inode, blk_index, disk_block);
            if (disk_block == 0)
                break;
            /* What the write leaves of the block stays: one it replaces whole is not read. */
            if ((blk_offset != 0 || size - bytes_written < IXFS_BLOCK_SIZE) &&
                ixfs_read_block(vol, disk_block, data_buf) != 0)
                break;
        }

        to_write = IXFS_BLOCK_SIZE - blk_offset;
        if (to_write > size - bytes_written)
            to_write = size - bytes_written;

        for (i = 0; i < to_write; i++)
            data_buf[blk_offset + i] = buffer[bytes_written + i];

        if (ixfs_write_block(vol, disk_block, data_buf) != 0) {
            if (fresh)
                ixfs_free_block(vol, disk_block);
            break;
        }
        if (fresh && ixfs_extent_map(&v->inode, blk_index, disk_block) != 0) {
            ixfs_free_block(vol, disk_block);   /* more extents than fit */
            break;
        }

        bytes_written += to_write;
        blk_offset = 0;
        blk_index++;
    }

    if (bytes_written == 0u)
        goto fail;

    /* The end is 64-bit: a write ending at 4 GiB must not wrap to 0 and leave
     * its bytes past EOF. */
    if ((uint64_t)offset + bytes_written > v->inode.i_size)
        v->inode.i_size = (uint64_t)offset + bytes_written;
    v->inode.i_mtime = ixfs_now();
    v->inode.i_atime = v->inode.i_mtime;
    if (ixfs_write_inode(vol, v->ino, &v->inode) != 0)
        goto fail;
    v->node.size = v->inode.i_size;
    kfree(data_buf);
    return (int)bytes_written;

fail:
    kfree(data_buf);
    v->inode = prior;
    return -1;
}

/* The most blocks one part of a write covers, so that a transaction of the
 * smallest volume holds the part and what goes with it. */
#define IXFS_WRITE_PART(vol) ((vol)->j.more >= IXFS_JOURNAL_MORE ? 8u : 4u)

/* Write a file in parts that each fit a transaction, cut at block ends. After
 * a crash each part is whole or absent. A failure past the first part returns
 * the bytes written before it. */
static int ixfs_file_write(struct vfs_node *node, uint32_t offset, uint32_t size, const uint8_t *buffer)
{
    struct ixfs_volume *vol = ((struct ixfs_vnode *)node->fs_data)->vol;
    const uint32_t part = IXFS_WRITE_PART(vol);
    uint32_t done = 0;

    if (vol->read_only || (uint64_t)offset + size > 0x100000000ull)
        return -1;                      /* past the last 32-bit offset it would start over at 0 */
    while (done < size) {               /* a write of no byte changes neither EOF nor times */
        const uint32_t at = offset + done;
        uint32_t n = part * IXFS_BLOCK_SIZE - at % IXFS_BLOCK_SIZE, blocks;
        int rc;

        if (n > size - done)
            n = size - done;
        /* The blocks it touches, the inode, and one a file grows out of or whose end it clears. */
        blocks = (at % IXFS_BLOCK_SIZE + n + IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE + 2u;
        if (ixfs_op_begin(vol, blocks, blocks) != 0)
            return done ? (int)done : -1;
        rc = ixfs_write_part(node, at, n, size - done - n, buffer + done);
        if (ixfs_op_end(vol, rc > 0) != 0)
            return done ? (int)done : -1;
        done += (uint32_t)rc;
        if ((uint32_t)rc < n)
            break;
    }
    return (int)done;
}

/* Forward declarations for file ops */
static int ixfs_vfs_stat(struct vfs_node *node, struct vfs_stat *st);
static int ixfs_vfs_truncate(struct vfs_node *node, uint64_t new_size);
static int ixfs_vfs_flush(struct vfs_node *node);
static int ixfs_l_set_attr(struct vfs_node *n, uint32_t a);
static int ixfs_l_set_times(struct vfs_node *n, const filetime_t *c, const filetime_t *m, const filetime_t *a);
static int ixfs_l_set_basic(struct vfs_node *n, const filetime_t *c, const filetime_t *m, const filetime_t *a,
                            uint32_t attributes);

/* Every operation on a volume runs under its lock (see ixfs_internal.h);
 * the unlocked bodies call each other directly, never through a table. */
#define IXFS_LOCKED(vol, expr) do { struct ixfs_volume *lv = (vol); \
                                    rc = -1; \
                                    if (ixfs_vol_lock(lv) == 0) { \
                                        rc = (expr); \
                                        ixfs_settle(lv); \
                                        ixfs_vol_unlock(lv); \
                                    } } while (0)

/* The same for a change: all of `expr`, or on a failure none of it. It takes
 * at most `slots` blocks of the journal and allocates at most `blocks`. */
#define IXFS_CHANGE(vol, slots, blocks, expr) do { struct ixfs_volume *cv = (vol); \
                                    rc = -1; \
                                    if (ixfs_vol_lock(cv) == 0) { \
                                        if (ixfs_op_begin(cv, slots, blocks) == 0) { \
                                            rc = (expr); \
                                            (void)ixfs_op_end(cv, rc == 0); \
                                        } \
                                        ixfs_vol_unlock(cv); \
                                    } } while (0)

static struct ixfs_volume *ixfs_node_vol(struct vfs_node *n)
{
    return ((struct ixfs_vnode *)n->fs_data)->vol;
}

static int ixfs_l_read(struct vfs_node *n, uint32_t off, uint32_t sz, uint8_t *b)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_file_read(n, off, sz, b, 1));
    return rc;
}

static int ixfs_l_read_quiet(struct vfs_node *n, uint32_t off, uint32_t sz, uint8_t *b)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_file_read(n, off, sz, b, 0));
    return rc;
}

static int ixfs_l_write(struct vfs_node *n, uint32_t off, uint32_t sz, const uint8_t *b)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_file_write(n, off, sz, b));
    return rc;
}

static int ixfs_l_stat(struct vfs_node *n, struct vfs_stat *st)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_vfs_stat(n, st));
    return rc;
}

static int ixfs_l_truncate(struct vfs_node *n, uint64_t sz)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(n), 2, 1, ixfs_vfs_truncate(n, sz));
    return rc;
}

static int ixfs_l_flush(struct vfs_node *n)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_vfs_flush(n));
    return rc;
}

/* The name of the file a node has open, copied under the volume lock: a
 * lookup writes a cached node's name under it (ixfs_finddir). */
static int ixfs_name_copy(struct vfs_node *n, char *out, uint32_t cap)
{
    uint32_t i;

    for (i = 0; i < VFS_MAX_NAME && n->name[i]; i++) {
        if (i + 1 >= cap) {
            out[0] = '\0';
            return -1;
        }
        out[i] = n->name[i];
    }
    out[i] = '\0';
    return 0;
}

static int ixfs_l_name(struct vfs_node *n, char *out, uint32_t cap)
{
    int rc;

    if (!out || cap == 0)
        return -1;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_name_copy(n, out, cap));
    return rc;
}

/* The label the superblock stores (UTF-8, NUL-ended in its 32 bytes). */
static int ixfs_volume_label(struct vfs_node *n, char *out, uint32_t cap)
{
    struct ixfs_volume *vol = ixfs_node_vol(n);
    uint32_t i;

    if (!vol || !out || cap == 0)
        return -1;
    for (i = 0; i < sizeof(vol->sb.s_volume_name) && vol->sb.s_volume_name[i]; i++) {
        if (i + 1 >= cap) {
            out[0] = '\0';
            return -1;
        }
        out[i] = (char)vol->sb.s_volume_name[i];
    }
    out[i] = '\0';
    return 0;
}

static int ixfs_l_volume_label(struct vfs_node *n, char *out, uint32_t cap)
{
    int rc;

    IXFS_LOCKED(ixfs_node_vol(n), ixfs_volume_label(n, out, cap));
    return rc;
}

/* What the volume says of itself: one IXFS block is a unit, in the device's
 * own sectors, and the free count is the bitmap's. Names are stored as UTF-8
 * with their case, and matched without it (ixfs_strcmp). */
static int ixfs_volume_info(struct vfs_node *n, struct vfs_volume_info *out, uint32_t want)
{
    static const char name[] = "IXFS";
    struct ixfs_volume *vol = ixfs_node_vol(n);

    if (!vol || !out)
        return -1;
    if (want & VFS_VOLINFO_SIZE) {
        uint32_t per_blk = IXFS_DEV_SECTORS_PER_BLK(vol->dev);
        uint64_t free_blocks;

        /* A superblock whose checksum failed at mount has no sizes to give. */
        if (vol->sb_damaged || per_blk == 0 || ixfs_groups_free(vol, &free_blocks) != 0)
            return -1;
        out->total_units = vol->sb.s_total_blocks;
        /* What the allocator can hand out: it takes a block only while both
         * the bitmap and the superblock count have one, and an interrupted
         * update leaves the superblock's a write behind the bitmap's. */
        out->free_units = (free_blocks < vol->sb.s_free_blocks) ? free_blocks : vol->sb.s_free_blocks;
        out->sectors_per_unit = per_blk;
        out->bytes_per_sector = vol->dev->sector_size;
    }
    out->serial = vol->sb.s_serial;
    out->created_unix = vol->sb.s_create_time;
    out->fs_flags = VFS_FS_CASE_PRESERVED | VFS_FS_UNICODE_ON_DISK |
                    (vol->read_only ? VFS_FS_READ_ONLY : 0u);
    out->max_component = IXFS_MAX_NAME - 1u;
    memcpy(out->fs_name, name, sizeof(name));
    return 0;
}

static int ixfs_l_volume_info(struct vfs_node *n, struct vfs_volume_info *out, uint32_t want)
{
    int rc;

    IXFS_LOCKED(ixfs_node_vol(n), ixfs_volume_info(n, out, want));
    return rc;
}

struct vfs_ops ixfs_file_ops = {
    .open    = ixfs_file_open,
    .close   = ixfs_file_close,
    .read    = ixfs_l_read,
    .read_quiet = ixfs_l_read_quiet,
    .write   = ixfs_l_write,
    .finddir = (void *)0,
    .create  = (void *)0,
    .unlink  = (void *)0,
    .rename  = (void *)0,
    .stat    = ixfs_l_stat,
    .truncate = ixfs_l_truncate,
    .mkdir   = (void *)0,
    .rmdir   = (void *)0,
    .set_attr = ixfs_l_set_attr,      /* a file's times and attributes are set as a folder's */
    .set_times = ixfs_l_set_times,
    .set_basic = ixfs_l_set_basic,
    .flush   = ixfs_l_flush,
    .name    = ixfs_l_name,
    .volume_label = ixfs_l_volume_label,
    .volume_info  = ixfs_l_volume_info,
};

/* --- VFS directory operations --- */

_Static_assert(IXFS_BLOCK_SIZE % sizeof(struct ixfs_dir_entry) == 0,
               "a directory entry never spans two listing blocks");

/* The two entries a folder has for itself and for the one above it. */
static int ixfs_dot_name(const char *name)
{
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

/* A name IXFS stores as one directory entry, by the rules Windows gives every
 * file name: not empty, not "." or "..", shorter than IXFS_MAX_NAME, and no
 * control character or any of " * / : < > ? \\ |. A separator in an entry
 * would name a file no path can reach again. */
static int ixfs_name_storable(const char *name)
{
    static const char refused[] = "\"*/:<>?\\|";
    uint32_t n;
    int k;

    if (!name || !name[0] || ixfs_dot_name(name))
        return 0;
    for (n = 0; name[n]; n++) {
        if (n + 1u >= IXFS_MAX_NAME || (uint8_t)name[n] < 0x20u)
            return 0;
        for (k = 0; refused[k]; k++)
            if (name[n] == refused[k])
                return 0;
    }
    return 1;
}

/* The index-th live entry of a directory into `out`: VFS_DIR_ENTRY,
 * VFS_DIR_END past the last, VFS_DIR_ERROR when a block of the directory
 * cannot be found or read or no buffer is free. Called under the volume lock. */
static int ixfs_readdir_into(struct vfs_node *node, uint32_t index, struct vfs_dirent *out)
{
    struct ixfs_vnode *v = (struct ixfs_vnode *)node->fs_data;
    struct ixfs_volume *vol = v->vol;
    uint32_t disk_block;
    struct ixfs_dir_entry *de;
    uint32_t count = 0;
    uint32_t total_entries;
    uint32_t i;
    uint8_t *data_buf;

    int rc = VFS_DIR_END;

    if (!v) return VFS_DIR_ERROR;

    total_entries = ixfs_dir_entries(&v->inode);

    data_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!data_buf) return VFS_DIR_ERROR;

    /* Walk through all entries, skipping deleted ones, until we reach index */
    for (i = 0; i < total_entries; i++) {
        disk_block = ixfs_get_block(vol, &v->inode, i / IXFS_DIRENTS_PER_BLOCK);
        if (disk_block == 0 || ixfs_read_block(vol, disk_block, data_buf) != 0) {
            rc = VFS_DIR_ERROR;   /* inside i_size, so a block must be there */
            break;
        }

        de = (struct ixfs_dir_entry *)data_buf + i % IXFS_DIRENTS_PER_BLOCK;

        /* Skip free/deleted entries, and a damaged one whose name has no end */
        if (de->d_inode == 0 || !ixfs_dirent_name_ok(de))
            continue;

        /* Skip . and .. */
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' ||
             (de->d_name[1] == '.' && de->d_name[2] == '\0')))
            continue;

        if (count == index) {
            ixfs_strcpy(out->name, de->d_name, VFS_MAX_NAME);
            out->inode = de->d_inode;

            /* The entry's type and metadata are its inode's: an inode that
             * cannot be read is a directory that cannot be read, never a
             * guessed file. The metadata goes with the entry, so a listing
             * takes no vnode for each child. */
            {
                struct ixfs_inode tmp;
                if (ixfs_read_inode(vol, de->d_inode, &tmp) != 0) {
                    kfree(data_buf);
                    return VFS_DIR_ERROR;
                }
                out->type = (tmp.i_mode & IXFS_S_DIR) ? VFS_DIRECTORY : VFS_FILE;
                out->no_file = ixfs_inode_is_free(&tmp) ? 1u : 0u;
                out->st.size = tmp.i_size;
                out->st.type = out->type;
                out->st.ctime = tmp.i_ctime;
                out->st.mtime = tmp.i_mtime;
                out->st.atime = tmp.i_atime;
                out->st.blocks = ixfs_inode_alloc_blocks(&tmp);
                out->has_stat = 1;
            }

            kfree(data_buf);
            return VFS_DIR_ENTRY;
        }
        count++;
    }

    kfree(data_buf);

    return rc;
}

/* A node found or made in the folder `dir`, as a lookup and a create hand it
 * out: named as the folder entry spells it, the folder as its parent. */
static struct vfs_node *ixfs_named_node(struct vfs_node *dir, struct ixfs_vnode *found, const char *stored)
{
    ixfs_strcpy(found->node.name, stored, VFS_MAX_NAME);
    found->node.parent = dir;
    return &found->node;
}

/* One pass over a folder's listing, each block read once. The
 * name has to be proven absent, as FAT32's create proves it
 * (fat32_create_file_vol): 0 when it is, 1 for a name found (in any case),
 * -1 for a block that cannot be read or a hole the folder's size covers. *slot
 * is the first free slot, IXFS_NO_SLOT when there is none, or the slot the
 * name was found in, whose block is then in `buf`. */
static int ixfs_name_scan(struct ixfs_volume *vol, struct ixfs_vnode *pv, const char *name,
                          uint8_t *buf, uint32_t *slot)
{
    uint32_t total = ixfs_dir_entries(&pv->inode);
    uint32_t i;

    *slot = IXFS_NO_SLOT;
    for (i = 0; i < total; i++) {
        const struct ixfs_dir_entry *de;
        uint32_t in_blk = i % IXFS_DIRENTS_PER_BLOCK;

        if (in_blk == 0) {
            uint32_t blk = ixfs_get_block(vol, &pv->inode, i / IXFS_DIRENTS_PER_BLOCK);

            if (blk == 0 || ixfs_read_block(vol, blk, buf) != 0)
                return -1;
        }
        de = (const struct ixfs_dir_entry *)buf + in_blk;
        if (de->d_inode == 0) {
            if (*slot == IXFS_NO_SLOT)
                *slot = i;
        } else if (ixfs_dirent_name_ok(de) && ixfs_strcmp(de->d_name, name)) {
            *slot = i;
            return 1;
        }
    }
    return 0;
}

int ixfs_root_lists(struct ixfs_volume *vol)
{
    const struct ixfs_inode *root = &vol->vnodes[0].inode;
    const struct ixfs_dir_entry *self = (const struct ixfs_dir_entry *)vol->blk_buf;
    uint32_t block;

    if ((root->i_mode & IXFS_S_TYPEMASK) != IXFS_S_DIR || ixfs_dir_entries(root) < 2u)      /* itself, its parent */
        return 0;
    block = ixfs_get_block(vol, root, 0);
    return block >= vol->sb.s_data_start && ixfs_read_block(vol, block, vol->blk_buf) == 0 &&
           self->d_inode == IXFS_ROOT_INODE && ixfs_dirent_name_ok(self) && ixfs_strcmp(self->d_name, ".");
}

/* ixfs_name_scan's answer, from the folder's index when it has one. Past
 * IXFS_HASH_THRESHOLD entries one is made; with no memory for it the folder
 * is scanned, and one cut short by a bad block serves this lookup only. */
static int ixfs_name_find(struct ixfs_volume *vol, struct ixfs_vnode *v, const char *name,
                          uint8_t *buf, uint32_t *slot)
{
    int found;

    if (!v->dir_hash && v->inode.i_size / sizeof(struct ixfs_dir_entry) > IXFS_HASH_THRESHOLD)
        ixfs_hash_build(vol, v);
    if (!v->dir_hash)
        return ixfs_name_scan(vol, v, name, buf, slot);
    found = ixfs_hash_lookup(vol, v, name, buf, slot);
    if (v->dir_hash->partial)
        ixfs_hash_free(v);
    return found;
}

static struct vfs_node *ixfs_finddir(struct vfs_node *node, const char *name)
{
    struct ixfs_vnode *v = (struct ixfs_vnode *)node->fs_data;
    struct ixfs_vnode *found;
    /* The entry's own spelling: a lookup is case-insensitive, so the caller's
     * is not the file's name. The node found also records this directory as
     * its parent, the one a delete-on-close unlinks through (vfs_release);
     * ixfs_vnode_reusable keeps a directory's slot while a child in use names
     * it. */
    char stored[IXFS_MAX_NAME];
    uint32_t slot, d_ino = 0;
    uint8_t *buf;

    if (!v)
        return (struct vfs_node *)0;
    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf)
        return (struct vfs_node *)0;
    if (ixfs_name_find(v->vol, v, name, buf, &slot) == 1) {
        const struct ixfs_dir_entry *de = (const struct ixfs_dir_entry *)buf + slot % IXFS_DIRENTS_PER_BLOCK;

        d_ino = de->d_inode;
        ixfs_strcpy(stored, de->d_name, IXFS_MAX_NAME);
    }
    /* Freed before the inode is read: that takes a block of its own, and with
     * memory for only one the file would read as missing. */
    kfree(buf);
    found = d_ino != 0 ? ixfs_get_vnode(v->vol, d_ino) : (struct ixfs_vnode *)0;
    if (found && ixfs_dot_name(stored))
        return &found->node;            /* known by its own name, in its own folder */
    return found ? ixfs_named_node(node, found, stored) : (struct vfs_node *)0;
}

/* A listing whose size ends inside an entry, or counts more entries than a
 * slot number holds, is damaged: nothing is written into it, and a name it
 * seems to lack is not proven missing. */
static int ixfs_listing_size_ok(const struct ixfs_inode *dir)
{
    return dir->i_size % sizeof(struct ixfs_dir_entry) == 0 &&
           dir->i_size / sizeof(struct ixfs_dir_entry) < IXFS_NO_SLOT;
}

/* VFS_NAME_* for `name` in `node`. A name whose inode is free has no file
 * behind it, so it is absent. Under the volume lock. */
static int ixfs_name_state(struct vfs_node *node, const char *name)
{
    struct ixfs_vnode *v = (struct ixfs_vnode *)node->fs_data;
    struct ixfs_inode inode;
    uint32_t slot, d_ino = 0;
    int found;
    uint8_t *buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);

    if (!buf)
        return VFS_NAME_UNKNOWN;
    found = ixfs_name_find(v->vol, v, name, buf, &slot);
    if (found == 1)
        d_ino = ((const struct ixfs_dir_entry *)buf + slot % IXFS_DIRENTS_PER_BLOCK)->d_inode;
    kfree(buf);                             /* the inode read takes a block of its own */
    if (found < 0 || (found == 1 && ixfs_read_inode(v->vol, d_ino, &inode) != 0))
        return VFS_NAME_UNKNOWN;
    if (found == 1 && !ixfs_inode_is_free(&inode))
        return VFS_NAME_PRESENT;
    return ixfs_listing_size_ok(&v->inode) ? VFS_NAME_ABSENT : VFS_NAME_UNKNOWN;
}

/* Make `name` in the folder `parent` and return its node holding one
 * reference, which the caller drops; NULL with *err -VFS_OPEN_EEXIST for a
 * name the folder has (never handed back as made: an exclusive create would
 * claim, and its caller then delete, someone else's file), -VFS_OPEN_EROFS on
 * a read-only volume, -1 otherwise. Runs inside an operation, which on a
 * failure drops every write and gives back every block; only what the vnodes
 * hold is put back here. */
/* 1 when one of the first n listing blocks of a folder is block blk. */
static int ixfs_listing_has_block(struct ixfs_volume *vol, struct ixfs_inode *dir, uint32_t n, uint32_t blk)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (ixfs_get_block(vol, dir, i) == blk)
            return 1;
    return 0;
}

static struct vfs_node *ixfs_create_node(struct vfs_node *parent, const char *name, uint8_t type,
                                         int *err)
{
    struct ixfs_vnode *pv = (struct ixfs_vnode *)parent->fs_data;
    struct ixfs_volume *vol;
    struct ixfs_inode new_inode, saved_dir;
    struct ixfs_dir_entry *de;
    struct ixfs_vnode *nv = (struct ixfs_vnode *)0;
    struct vfs_node *made = (struct vfs_node *)0;
    uint32_t new_ino, dir_block, total_entries, free_slot, slot, child_blk = 0;
    uint8_t *lbuf, *ibuf, *cbuf = (uint8_t *)0;
    int found, reread = 0;

    *err = -1;
    if (!pv) return made;
    vol = pv->vol;
    if (vol->read_only) {
        *err = -VFS_OPEN_EROFS;
        return made;
    }
    if (!ixfs_name_storable(name) || !ixfs_listing_size_ok(&pv->inode))
        return made;

    saved_dir = pv->inode;
    lbuf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    ibuf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (type == VFS_DIRECTORY)
        cbuf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!lbuf || !ibuf || (type == VFS_DIRECTORY && !cbuf))
        goto out;

    found = ixfs_name_scan(vol, pv, name, lbuf, &free_slot);
    if (found != 0) {
        if (found > 0)
            *err = -VFS_OPEN_EEXIST;
        goto out;
    }
    total_entries = ixfs_dir_entries(&pv->inode);

    /* Reserve first, before anything else is read: a block the folder grows
     * by and a new folder's own block come from the allocator in memory. Then
     * a free inode is found (0 = reserved, 1 = root). The
     * block the entry goes in is ready in lbuf: a free slot's block (read
     * again unless the scan read it last), the part-filled last block the
     * scan read last, or for an append that starts a block, that block
     * zeroed: one already mapped past the listing, if it is none of the
     * listing's own, or a new one the folder grows by. */
    if (free_slot != IXFS_NO_SLOT) {
        slot = free_slot;
        dir_block = ixfs_get_block(vol, &pv->inode, slot / IXFS_DIRENTS_PER_BLOCK);
        if (dir_block == 0)
            goto out;
        /* Read once the reservations hold, so a full volume reads nothing. */
        reread = slot / IXFS_DIRENTS_PER_BLOCK != (total_entries - 1) / IXFS_DIRENTS_PER_BLOCK;
    } else {
        slot = total_entries;
        dir_block = ixfs_get_block(vol, &pv->inode, slot / IXFS_DIRENTS_PER_BLOCK);
        if (slot % IXFS_DIRENTS_PER_BLOCK != 0) {
            /* A part-filled last block that is also an earlier listing
             * block would take the entry over a live one. */
            if (dir_block == 0 ||
                ixfs_listing_has_block(vol, &pv->inode, slot / IXFS_DIRENTS_PER_BLOCK, dir_block))
                goto out;
            /* The size is about to cover the rest of it. */
            memset(lbuf + (slot % IXFS_DIRENTS_PER_BLOCK) * sizeof(struct ixfs_dir_entry), 0,
                   IXFS_BLOCK_SIZE - (slot % IXFS_DIRENTS_PER_BLOCK) * sizeof(struct ixfs_dir_entry));
        } else if (dir_block != 0) {
            if (ixfs_listing_has_block(vol, &pv->inode, slot / IXFS_DIRENTS_PER_BLOCK, dir_block))
                goto out;   /* the append block is a listing block too */
            memset(lbuf, 0, IXFS_BLOCK_SIZE);
        } else {
            dir_block = ixfs_add_block_to_extent(vol, &pv->inode);
            if (dir_block == 0)
                goto out;
            memset(lbuf, 0, IXFS_BLOCK_SIZE);
            /* Grown at the append position (not after a hole), onto a block
             * that is none of the listing's own: a bitmap that calls a
             * listing block free hands it out again. */
            if (ixfs_get_block(vol, &pv->inode, slot / IXFS_DIRENTS_PER_BLOCK) != dir_block ||
                ixfs_listing_has_block(vol, &saved_dir, slot / IXFS_DIRENTS_PER_BLOCK, dir_block))
                goto out;
        }
    }
    if (type == VFS_DIRECTORY) {
        child_blk = ixfs_alloc_block(vol);
        if (child_blk == 0)
            goto out;
        /* Nor may the new folder's block be one of the parent's listing: a
         * bitmap that calls one free hands it out again. */
        if (child_blk == dir_block ||
            ixfs_listing_has_block(vol, &pv->inode,
                                   (total_entries + IXFS_DIRENTS_PER_BLOCK - 1) / IXFS_DIRENTS_PER_BLOCK, child_blk))
            goto out;
    }
    new_ino = ixfs_find_free_inode(vol, ibuf);
    if (new_ino == 0 || (reread && ixfs_read_block(vol, dir_block, lbuf) != 0))
        goto out;

    if (type == VFS_DIRECTORY) {
        memset(cbuf, 0, IXFS_BLOCK_SIZE);
        de = (struct ixfs_dir_entry *)cbuf;
        de[0].d_inode = new_ino;
        ixfs_strcpy(de[0].d_name, ".", IXFS_MAX_NAME);
        de[1].d_inode = pv->ino;
        ixfs_strcpy(de[1].d_name, "..", IXFS_MAX_NAME);
        if (ixfs_write_block(vol, child_blk, cbuf) != 0)
            goto out;
    }
    if (slot == total_entries) {        /* the folder covers the whole block, the free slots too */
        pv->inode.i_size = ((uint64_t)slot / IXFS_DIRENTS_PER_BLOCK + 1u) * IXFS_BLOCK_SIZE;
        if (ixfs_write_inode_buf(vol, pv->ino, &pv->inode, ibuf) != 0)
            goto out;
    }

    memset(&new_inode, 0, sizeof(new_inode));
    new_inode.i_mode = (type == VFS_DIRECTORY)
                      ? (IXFS_S_DIR | IXFS_PERM_DIR)
                      : (IXFS_S_FILE | IXFS_PERM_FILE);
    new_inode.i_links = 1;
    {
        uint32_t now = ixfs_now();
        new_inode.i_ctime = now;
        new_inode.i_mtime = now;
        new_inode.i_atime = now;
    }

    if (type != VFS_DIRECTORY) {
        /* Regular files start as inline (no block allocation needed) */
        new_inode.i_extent_flags = IXFS_INLINE;
    } else {
        /* A folder starts with its reserved block holding . and .. */
        new_inode.i_extents[0].e_start = (uint64_t)child_blk;
        new_inode.i_extents[0].e_count = 1;
        new_inode.i_extent_count = 1;
        new_inode.i_blocks = 1;
        new_inode.i_size = IXFS_BLOCK_SIZE;     /* the whole block, the free slots too */
    }

    /* The inode, then its node held, then the name. */
    if (ixfs_write_inode_buf(vol, new_ino, &new_inode, ibuf) != 0)
        goto out;
    vol->sb.s_free_inodes--;
    nv = ixfs_get_vnode(vol, new_ino);
    if (!nv)
        goto out;
    (void)ixfs_named_node(parent, nv, name);
    nv->node.ref_count++;

    de = (struct ixfs_dir_entry *)lbuf + slot % IXFS_DIRENTS_PER_BLOCK;
    de->d_inode = new_ino;
    ixfs_strcpy(de->d_name, name, IXFS_MAX_NAME);
    if (ixfs_write_block(vol, dir_block, lbuf) != 0) {
        nv->node.ref_count--;
        nv->ino = 0;                    /* the slot retires, as an unlink retires it */
        goto out;
    }

    /* Invalidate hash index -- will rebuild on next finddir */
    ixfs_hash_free(pv);
    *err = 0;
    made = &nv->node;
out:
    if (!made)
        pv->inode = saved_dir;
    pv->node.size = pv->inode.i_size;
    kfree(cbuf);
    kfree(ibuf);
    kfree(lbuf);
    return made;
}

static int ixfs_unlink(struct vfs_node *parent, const char *name)
{
    struct ixfs_vnode *pv = (struct ixfs_vnode *)parent->fs_data;
    struct ixfs_volume *vol = pv->vol;
    uint32_t total_entries;
    uint32_t i, dir_block = 0;
    uint8_t *data_buf, *ibuf;

    if (!pv || !name || ixfs_dot_name(name)) return -1;
    if (vol->read_only) return -1;

    total_entries = ixfs_dir_entries(&pv->inode);

    data_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!data_buf) return -1;

    for (i = 0; i < total_entries; i++) {
        uint32_t bi = i / IXFS_DIRENTS_PER_BLOCK;
        uint32_t bo = i % IXFS_DIRENTS_PER_BLOCK;
        struct ixfs_dir_entry *de;

        if (bo == 0) {                  /* each listing block is read once */
            dir_block = ixfs_get_block(vol, &pv->inode, bi);
            if (dir_block == 0 || ixfs_read_block(vol, dir_block, data_buf) != 0)
                break;
        }

        de = (struct ixfs_dir_entry *)data_buf + bo;

        if (de->d_inode != 0 && ixfs_dirent_name_ok(de) && ixfs_strcmp(de->d_name, name)) {
            struct ixfs_inode target, gone;
            uint32_t target_ino = de->d_inode;
            uint32_t j;
            int had_file;

            /* Read the target inode */
            if (ixfs_read_inode(vol, target_ino, &target) != 0) {
                kfree(data_buf);
                return -1;
            }

            /* If it's a directory, check it's empty first */
            if (target.i_mode & IXFS_S_DIR) {
                uint32_t d_total = ixfs_dir_entries(&target);
                uint32_t d_real = 0;
                uint32_t d_idx;
                uint8_t *dir_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
                if (!dir_buf) { kfree(data_buf); return -1; }

                /* Each listing block is read once, and the first child
                 * found ends the scan: one is enough to refuse. */
                for (d_idx = 0; d_idx < d_total && d_real == 0; ) {
                    uint32_t d_bi = d_idx / IXFS_DIRENTS_PER_BLOCK;
                    uint32_t d_blk = ixfs_get_block(vol, &target, d_bi);
                    uint32_t d_stop = (d_bi + 1u) * IXFS_DIRENTS_PER_BLOCK;

                    /* A listing block that is missing or cannot be read
                     * may hold children: the folder is not known empty,
                     * so nothing is deleted. */
                    if (d_blk == 0 || ixfs_read_block(vol, d_blk, dir_buf) != 0) {
                        kfree(dir_buf);
                        kfree(data_buf);
                        return -1;
                    }
                    if (d_stop > d_total)
                        d_stop = d_total;
                    for (; d_idx < d_stop; d_idx++) {
                        const struct ixfs_dir_entry *child = (const struct ixfs_dir_entry *)dir_buf +
                                                             d_idx % IXFS_DIRENTS_PER_BLOCK;

                        if (child->d_inode == 0)
                            continue;
                        /* Skip . and .. */
                        if (child->d_name[0] == '.' &&
                            (child->d_name[1] == '\0' ||
                             (child->d_name[1] == '.' && child->d_name[2] == '\0')))
                            continue;
                        d_real = 1;
                        break;
                    }
                }
                kfree(dir_buf);

                if (d_real > 0) {
                    kfree(data_buf);
                    return -1;  /* directory not empty */
                }
            }

            /* The inode and the name, and only then the blocks: a write that
             * fails before them changes nothing, and the file stays. A name
             * with a free inode behind it (kept by the mount check) has
             * nothing to free: only the entry goes. */
            had_file = !ixfs_inode_is_free(&target);
            memset(&gone, 0, sizeof(gone));
            ibuf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
            de->d_inode = 0;
            de->d_name[0] = '\0';
            if (!ibuf || (had_file && ixfs_write_inode_buf(vol, target_ino, &gone, ibuf) != 0) ||
                ixfs_write_block(vol, dir_block, data_buf) != 0) {
                kfree(ibuf);
                kfree(data_buf);
                return -1;
            }
            kfree(ibuf);
            if (had_file) {
                ixfs_free_all_extents(vol, &target);
                vol->sb.s_free_inodes++;
            }

            /* Remove from vnode cache if present */
            for (j = 0; j < vol->vnode_count; j++) {
                if (vol->vnodes[j].ino == target_ino) {
                    vol->vnodes[j].ino = 0;
                    break;
                }
            }

            /* Invalidate hash index -- will rebuild on next finddir */
            ixfs_hash_free(pv);

            kfree(data_buf);
            return 0;
        }
    }

    kfree(data_buf);
    return -1;  /* file not found */
}

/* Rename a file or directory within the same parent directory. A name
 * another entry holds is refused, and so is VFS_RENAME_REPLACE_EXISTING,
 * which IXFS does not offer yet. */
static int ixfs_rename(struct vfs_node *parent, const char *old_name,
               const char *new_name, uint32_t flags)
{
    struct ixfs_vnode *pv = (struct ixfs_vnode *)parent->fs_data;
    struct ixfs_volume *vol = pv->vol;
    uint32_t total_entries, i;
    uint32_t have = 0, src_block = 0, src_slot = 0;
    int same = 0;
    uint8_t *data_buf;

    if (!pv || !old_name || ixfs_dot_name(old_name) || !new_name || !ixfs_name_storable(new_name))
        return -1;
    if (vol->read_only)
        return -1;

    if (flags & VFS_RENAME_REPLACE_EXISTING) {
        klog(LOG_WARN, "ixfs",
             "rename: REPLACE_EXISTING not supported (refused)");
        return -1;
    }

    total_entries = ixfs_dir_entries(&pv->inode);

    data_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!data_buf) return -1;

    /* The new name may not be another entry's, as lookup folds names: two
     * entries alike would let lookup answer one and unlink remove the other,
     * and the mount check would refuse the volume for writing. A change of
     * case to the entry itself is a rename like any other. A listing that
     * cannot be read may hold the name, so nothing is renamed. Both names are
     * looked for in one pass that reads each listing block once. */
    same = ixfs_strcmp(old_name, new_name);
    for (i = 0; i < total_entries && !(same && src_block != 0); i++) {
        uint32_t slot = i % IXFS_DIRENTS_PER_BLOCK;
        const struct ixfs_dir_entry *de = (const struct ixfs_dir_entry *)data_buf + slot;

        if (slot == 0) {
            have = ixfs_get_block(vol, &pv->inode, i / IXFS_DIRENTS_PER_BLOCK);
            if (have == 0 || ixfs_read_block(vol, have, data_buf) != 0)
                goto fail;
        }
        if (de->d_inode == 0 || !ixfs_dirent_name_ok(de))
            continue;
        if (!same && ixfs_strcmp(de->d_name, new_name))
            goto fail;          /* the name is taken */
        if (src_block == 0 && ixfs_strcmp(de->d_name, old_name)) {
            src_block = have;
            src_slot = slot;
        }
    }
    if (src_block == 0 || (src_block != have && ixfs_read_block(vol, src_block, data_buf) != 0))
        goto fail;              /* not found */

    {
        struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)data_buf + src_slot;
        struct ixfs_inode dir = pv->inode;
        uint32_t d_ino = de->d_inode;
        uint32_t k;

        dir.i_mtime = ixfs_now();
        ixfs_strcpy(de->d_name, new_name, IXFS_MAX_NAME);
        if (ixfs_write_block(vol, src_block, data_buf) != 0 || ixfs_write_inode(vol, pv->ino, &dir) != 0)
            goto fail;
        pv->inode = dir;

        /* The node a handle holds open is named by the new entry from now
         * on, and the directory's hash index, keyed on the old name, is
         * rebuilt on the next lookup. Both under the volume lock the caller
         * holds, as a lookup writes them. */
        for (k = 0; k < vol->vnode_count; k++) {
            if (vol->vnodes[k].ino == d_ino)
                ixfs_strcpy(vol->vnodes[k].node.name, new_name, VFS_MAX_NAME);
        }
        ixfs_hash_free(pv);
    }
    kfree(data_buf);
    return 0;

fail:
    kfree(data_buf);
    return -1;
}

/* VFS-compatible stat: called by vfs_stat() */
static int ixfs_vfs_stat(struct vfs_node *node, struct vfs_stat *st)
{
    struct ixfs_vnode *v;
    if (!node || !st || !node->fs_data)
        return -1;

    v = (struct ixfs_vnode *)node->fs_data;
    st->size   = v->inode.i_size;
    st->type   = node->type;
    st->ctime  = v->inode.i_ctime;
    st->mtime  = v->inode.i_mtime;
    st->atime  = v->inode.i_atime;
    st->blocks = ixfs_inode_alloc_blocks(&v->inode);   /* allocated, holes excluded */
    return 0;
}

/* Whether an extent-mapped inode's map is self-consistent: its runs cover
 * exactly i_blocks logical blocks, every mapped run lies inside the data
 * region (64-bit arithmetic, so no run wraps), and no two runs share a block. Nothing is freed or remapped
 * from a map that fails this. */
static int ixfs_extent_map_sane(const struct ixfs_volume *vol, const struct ixfs_inode *in)
{
    uint64_t logical = 0;
    uint32_t ei, k, ne = ixfs_extent_count_clamped(in);

    if (in->i_extent_count > IXFS_INLINE_EXTENTS)
        return 0;
    for (ei = 0; ei < ne; ei++) {
        uint64_t start = in->i_extents[ei].e_start;
        uint64_t n = in->i_extents[ei].e_count;

        if (start != 0 && (start < vol->sb.s_data_start || start + n > vol->sb.s_total_blocks))
            return 0;
        for (k = 0; start != 0 && k < ei; k++) {
            uint64_t s2 = in->i_extents[k].e_start, n2 = in->i_extents[k].e_count;

            if (s2 != 0 && start < s2 + n2 && s2 < start + n)
                return 0;   /* two runs share a block */
        }
        logical += n;
    }
    return logical == in->i_blocks;
}

/* Free the blocks `in` maps at logical blocks from..i_blocks-1; holes own
 * none. The map has passed ixfs_extent_map_sane. */
static void ixfs_free_from(struct ixfs_volume *vol, const struct ixfs_inode *in, uint32_t from)
{
    uint64_t logical = 0;
    uint32_t ei, ne = ixfs_extent_count_clamped(in), j;

    for (ei = 0; ei < ne; ei++) {
        uint64_t start = in->i_extents[ei].e_start;
        uint32_t n = in->i_extents[ei].e_count;

        for (j = 0; start != 0 && j < n; j++)
            if (logical + j >= from && logical + j < in->i_blocks)
                ixfs_free_block(vol, (uint32_t)(start + j));
        logical += n;
    }
}

/* Zero the bytes past EOF in the block that holds it, before EOF moves out
 * past them (a write beyond EOF or a growing truncate): a shrink leaves
 * those bytes as they were, so they are cleared here, while still past EOF
 * and unreadable, rather than at shrink time inside the old file. */
static int ixfs_zero_past_eof(struct ixfs_volume *vol, struct ixfs_vnode *v)
{
    uint32_t tail = (uint32_t)(v->inode.i_size % IXFS_BLOCK_SIZE), blk, k;
    uint64_t idx = v->inode.i_size / IXFS_BLOCK_SIZE;
    uint8_t *b;
    int rc;

    if (tail == 0u || (v->inode.i_extent_flags & IXFS_INLINE) || idx >= v->inode.i_blocks)
        return 0;
    if (!ixfs_extent_map_sane(vol, &v->inode))
        return -1;   /* never write through a map that may name another file's block */
    blk = ixfs_get_block(vol, &v->inode, (uint32_t)idx);
    if (blk == 0u)
        return 0;   /* a hole reads as zeros */
    b = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!b)
        return -1;
    rc = ixfs_read_block(vol, blk, b);
    for (k = tail; rc == 0 && k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0;
    if (rc == 0)
        rc = ixfs_write_block(vol, blk, b);
    kfree(b);
    return rc;
}

/* Shrink an extent-mapped file to new_size (smaller than its size). The
 * shortened inode is written before any block it drops is released, so a
 * failure leaves the inode, the file and the allocator as they were. No byte inside the old file is touched. The
 * retained block count is 64-bit: a 32-bit round-up near 4 GiB wraps to 0. */
static int ixfs_shrink(struct ixfs_volume *vol, struct ixfs_vnode *v, uint64_t new_size)
{
    struct ixfs_inode before = v->inode, staged = v->inode;
    uint64_t keep64 = new_size / IXFS_BLOCK_SIZE + ((new_size % IXFS_BLOCK_SIZE) != 0u);
    uint32_t old_blocks = before.i_blocks;
    uint32_t new_blocks = keep64 < old_blocks ? (uint32_t)keep64 : old_blocks;
    uint32_t kept = 0, ei = 0, k, ne = ixfs_extent_count_clamped(&before);

    if (!ixfs_extent_map_sane(vol, &before)) {
        klog(LOG_ERROR, "ixfs", "IXFS: inode %u extent map is damaged, truncate refused",
             (uint64_t)v->ino);
        return -1;
    }
    /* Keep the extents covering logical blocks 0..new_blocks-1, the last one
     * trimmed, and drop the rest from the count as well. */
    for (; ei < ne && kept < new_blocks; ei++) {
        if (kept + staged.i_extents[ei].e_count > new_blocks)
            staged.i_extents[ei].e_count = new_blocks - kept;
        kept += staged.i_extents[ei].e_count;
    }
    for (k = ei; k < ne; k++) {
        staged.i_extents[k].e_start = 0;
        staged.i_extents[k].e_count = 0;
    }
    staged.i_extent_count = (uint8_t)ei;
    staged.i_size = new_size;
    staged.i_blocks = new_blocks;
    staged.i_mtime = ixfs_now();

    if (ixfs_write_inode(vol, v->ino, &staged) != 0)
        return -1;
    v->inode = staged;
    ixfs_free_from(vol, &before, new_blocks);
    return 0;
}

/* VFS-compatible truncate: called by vfs_truncate() */
static int ixfs_vfs_truncate(struct vfs_node *node, uint64_t new_size)
{
    struct ixfs_vnode *v;
    struct ixfs_volume *vol;
    struct ixfs_inode staged;

    if (!node || !node->fs_data)
        return -1;

    /* Only truncate files */
    if (node->type & VFS_DIRECTORY)
        return -1;

    v = (struct ixfs_vnode *)node->fs_data;
    vol = v->vol;   /* the vnode's own volume, never the first mounted one */
    if (!vol || vol->read_only)
        return -1;
    if (new_size == v->inode.i_size)
        return 0;                   /* as SetEndOfFile at the end the file has: no time moves */

    if (v->inode.i_extent_flags & IXFS_INLINE) {
        /* An inline file's i_extents hold its bytes, not extents: never
         * walk them as block runs. Within capacity the bytes are trimmed
         * or zero-extended in place; past it the file is promoted and the
         * extension is a sparse hole. */
        uint32_t cur = v->inode.i_size, i;

        if (cur > IXFS_INLINE_MAX)
            return -1;   /* malformed inline inode */
        if (new_size <= IXFS_INLINE_MAX) {
            staged = v->inode;      /* the cached inode changes only with the one on the disk */
            for (i = (uint32_t)new_size; i < IXFS_INLINE_MAX; i++)
                ((uint8_t *)staged.i_extents)[i] = 0;
        } else {
            if (ixfs_promote_inline(vol, v, &staged) != 0)
                return -1;
        }
    } else if (new_size < v->inode.i_size) {
        /* The shrink has recorded the inode; nothing is left to write. */
        if (ixfs_shrink(vol, v, new_size) != 0)
            return -1;
        node->size = v->inode.i_size;
        return 0;
    } else {
        /* Extend: the bytes past the old EOF read as zeros (sparse file) */
        if (new_size > v->inode.i_size && ixfs_zero_past_eof(vol, v) != 0)
            return -1;
        staged = v->inode;
    }

    staged.i_size = new_size;
    staged.i_mtime = ixfs_now();
    if (ixfs_write_inode(vol, v->ino, &staged) != 0)
        return -1;                  /* a stat and a read still see the file as it was */
    v->inode = staged;
    node->size = staged.i_size;
    return 0;
}

/* VFS set_attr: the Windows attributes a file or folder gets (FILE_ATTRIBUTE_*). A v2 inode keeps
 * read-only alone, as the owner's write bit (a read-only file is one nobody may write); archive
 * and normal say nothing it keeps. Hidden, system and the rest wait for the v3 inode's Win32
 * attribute field (i_win32_attrs): until then they are refused, not dropped. The times stay:
 * setting attributes is no write to the file. */
#define IXFS_ATTR_KEPT (VFS_ATTR_READONLY | VFS_ATTR_ARCHIVE | 0x10u /* directory */ | 0x80u /* normal */)
static int ixfs_vfs_set_basic(struct vfs_node *node, const filetime_t *ctime_p, const filetime_t *mtime_p,
                              const filetime_t *atime_p, uint32_t attributes)
{
    struct ixfs_vnode *v;
    struct ixfs_inode staged;
    const uint16_t write = IXFS_S_IWUSR | IXFS_S_IWGRP | IXFS_S_IWOTH;

    if (!node || !node->fs_data)
        return -1;
    v = (struct ixfs_vnode *)node->fs_data;
    if (v->vol->read_only || (attributes & ~IXFS_ATTR_KEPT))
        return -1;
    staged = v->inode;              /* published only once it is on the disk */
    if (attributes & VFS_ATTR_READONLY)
        staged.i_mode = (uint16_t)(staged.i_mode & ~write);
    else if (attributes && !(staged.i_mode & IXFS_S_IWUSR))
        staged.i_mode = (uint16_t)(staged.i_mode | IXFS_S_IWUSR);
    if (ctime_p)
        staged.i_ctime = ctime_p->seconds;
    if (mtime_p)
        staged.i_mtime = mtime_p->seconds;
    if (atime_p)
        staged.i_atime = atime_p->seconds;
    if (__builtin_memcmp(&staged, &v->inode, sizeof(staged)) == 0)
        return 0;
    if (ixfs_write_inode(v->vol, v->ino, &staged) != 0)
        return -1;
    v->inode = staged;
    return 0;
}

/* VFS set_attr and set_times: the parts of set_basic, which sets both in one inode write. */
static int ixfs_vfs_set_attr(struct vfs_node *node, uint32_t attributes)
{
    if (!attributes)
        attributes = 0x80u;         /* normal: 0 is no attribute to set_basic */
    return ixfs_vfs_set_basic(node, (const filetime_t *)0, (const filetime_t *)0, (const filetime_t *)0,
                              attributes);
}

static int ixfs_vfs_set_times(struct vfs_node *node, const filetime_t *ctime_p, const filetime_t *mtime_p,
                              const filetime_t *atime_p)
{
    return ixfs_vfs_set_basic(node, ctime_p, mtime_p, atime_p, 0);
}

/* VFS-compatible flush: what the volume owes is on the medium when it returns 0. */
static int ixfs_vfs_flush(struct vfs_node *node)
{
    struct ixfs_vnode *v;
    if (!node || !node->fs_data)
        return -1;

    v = (struct ixfs_vnode *)node->fs_data;
    if (v->vol->writes_lost)
        return -1;  /* a write this mount acknowledged was dropped when it went read-only */
    if (v->vol->read_only)
        return 0;   /* nothing can be dirty on a read-only mount */
    /* With nothing owed, only the device's own cache is left; a commit ends
     * with its record past the device's cache. */
    if (!ixfs_owes_writes(v->vol))
        return ixfs_sync(v->vol);
    return ixfs_commit(v->vol);
}

static int ixfs_l_readdir_entry(struct vfs_node *n, uint32_t i, struct vfs_dirent *out)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_readdir_into(n, i, out));
    return rc;
}

static int ixfs_l_name_state(struct vfs_node *n, const char *name)
{
    int rc;
    IXFS_LOCKED(ixfs_node_vol(n), ixfs_name_state(n, name));
    return rc;
}

static struct vfs_node *ixfs_l_finddir(struct vfs_node *n, const char *name)
{
    struct vfs_node *r;
    struct ixfs_volume *vol = ixfs_node_vol(n);

    if (ixfs_vol_lock(vol) != 0)
        return (struct vfs_node *)0;
    r = ixfs_finddir(n, name);
    ixfs_settle(vol);
    ixfs_vol_unlock(vol);
    return r;
}

static struct vfs_node *ixfs_create_locked(struct vfs_node *p, const char *name, uint8_t type, int *err,
                                           int hold)
{
    struct ixfs_volume *vol = ixfs_node_vol(p);
    struct vfs_node *made = (struct vfs_node *)0;

    *err = -1;
    if (ixfs_vol_lock(vol) != 0)
        return made;
    if (ixfs_op_begin(vol, 3, 2) == 0) {
        made = ixfs_create_node(p, name, type, err);
        (void)ixfs_op_end(vol, made != 0);
        if (made && !hold)
            made->ref_count--;
    } else if (vol->read_only) {
        *err = -VFS_OPEN_EROFS;
    }
    ixfs_vol_unlock(vol);
    return made;
}

static struct vfs_node *ixfs_l_create_node(struct vfs_node *p, const char *name, uint8_t type,
                                           int *err)
{
    return ixfs_create_locked(p, name, type, err, 1);
}

static int ixfs_l_create(struct vfs_node *p, const char *name, uint8_t type)
{
    int err;

    if (ixfs_create_locked(p, name, type, &err, 0))
        return 0;
    return err == -VFS_OPEN_EROFS ? err : -1;
}

static int ixfs_l_unlink(struct vfs_node *p, const char *name)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(p), 2, 0, ixfs_unlink(p, name));
    return rc;
}

static int ixfs_l_rename(struct vfs_node *p, const char *o, const char *n, uint32_t f)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(p), 2, 0, ixfs_rename(p, o, n, f));
    return rc;
}

static int ixfs_l_mkdir(struct vfs_node *p, const char *name)
{
    return ixfs_l_create(p, name, VFS_DIRECTORY);
}

static int ixfs_l_rmdir(struct vfs_node *p, const char *name)
{
    return ixfs_l_unlink(p, name);      /* which refuses a folder that is not empty */
}

static int ixfs_l_set_attr(struct vfs_node *n, uint32_t a)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(n), 1, 0, ixfs_vfs_set_attr(n, a));
    return rc;
}

static int ixfs_l_set_times(struct vfs_node *n, const filetime_t *c, const filetime_t *m,
                            const filetime_t *a)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(n), 1, 0, ixfs_vfs_set_times(n, c, m, a));
    return rc;
}

static int ixfs_l_set_basic(struct vfs_node *n, const filetime_t *c, const filetime_t *m, const filetime_t *a,
                            uint32_t attributes)
{
    int rc;
    IXFS_CHANGE(ixfs_node_vol(n), 1, 0, ixfs_vfs_set_basic(n, c, m, a, attributes));
    return rc;
}

struct vfs_ops ixfs_dir_ops = {
    .open    = ixfs_file_open,
    .close   = ixfs_file_close,
    .read    = (void *)0,
    .write   = (void *)0,
    .readdir_entry = ixfs_l_readdir_entry,
    .finddir = ixfs_l_finddir,
    .name_state = ixfs_l_name_state,
    .create  = ixfs_l_create,
    .create_node = ixfs_l_create_node,
    .unlink  = ixfs_l_unlink,
    .rename  = ixfs_l_rename,
    .stat    = ixfs_l_stat,
    .truncate = (void *)0,
    .mkdir   = ixfs_l_mkdir,
    .rmdir   = ixfs_l_rmdir,
    .set_attr = ixfs_l_set_attr,
    .set_times = ixfs_l_set_times,
    .set_basic = ixfs_l_set_basic,
    .flush   = ixfs_l_flush,
    .name    = ixfs_l_name,
    .volume_label = ixfs_l_volume_label,
    .volume_info  = ixfs_l_volume_info,
};
