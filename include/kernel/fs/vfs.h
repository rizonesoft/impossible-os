/* ============================================================================
 * vfs.h -- Virtual Filesystem with Windows-style Drive Letters
 *
 * Drive letter mounting: A:\, C:\, D:\ etc.
 * Backslash path parsing: C:\Users\Default\file.txt
 * Pluggable filesystem drivers (IXFS, FAT32).
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/sched/mutex.h"

/* Maximum limits */
#define VFS_MAX_NAME     256
#define VFS_MAX_PATH     512
#define VFS_MAX_DRIVES   26     /* A: through Z: */

/* Bulletproofing: drive count must be exactly 26 (A-Z) */
_Static_assert(VFS_MAX_DRIVES == 26, "VFS drive letters must be A-Z (26)");

/* Node types */
#define VFS_FILE         0x01
#define VFS_DIRECTORY    0x02
#define VFS_MOUNTPOINT   0x04

/* Open flags */
#define VFS_O_READ       0x01
#define VFS_O_WRITE      0x02
#define VFS_O_CREATE     0x04
#define VFS_O_APPEND     0x08
#define VFS_O_TRUNC      0x10
#define VFS_O_DELETE_ON_CLOSE  0x20
#define VFS_O_EXCL       0x40   /* with VFS_O_CREATE: fail if the name exists */
#define VFS_O_SUPERSEDE  0x2000 /* with VFS_O_TRUNC: the open replaces the file,
                                 * which needs the delete reservation (others
                                 * must share delete) rather than write access */
#define VFS_O_NONDIR     0x4000 /* the open replaces a file (a native overwrite
                                 * or supersede): a directory collides, refused
                                 * before its driver is asked */
#define VFS_O_DIRECTORY  0x8000 /* the open is of a directory only: a file is
                                 * refused, and a create makes a directory */
#define VFS_O_NOTDIR     0x10000 /* the open is of a file only: a directory is refused */
#define VFS_O_DELETE     0x1000 /* the open may delete the file (a native
                                 * DELETE right): shared only by FILE_SHARE_DELETE */
#define VFS_O_SHARE_EXACT 0x800 /* bits 10:8 are the share mode as given: 0
                                 * shares nothing (a native ShareAccess) */
#define VFS_O_NTATTRS    0x20000 /* a native overwrite or supersede: bits 31:24
                                  * carry the caller's FileAttributes, and the
                                  * file keeps its hidden and system bits only
                                  * for a caller who asks for them */
#define VFS_O_ATTR_SHIFT 24
#define VFS_O_ATTR_MASK  0xFF000000u

/* File attributes, the Windows FILE_ATTRIBUTE_* values (FAT stores the same). */
#define VFS_ATTR_READONLY 0x01u
#define VFS_ATTR_HIDDEN   0x02u
#define VFS_ATTR_SYSTEM   0x04u
#define VFS_ATTR_ARCHIVE  0x20u

/* The attributes a VFS_O_NTATTRS open asked for. */
static inline uint32_t vfs_open_attrs(uint32_t flags)
{
    return (flags & VFS_O_ATTR_MASK) >> VFS_O_ATTR_SHIFT;
}

/* Flags for vfs_rename_ex / vfs_node_ops::rename. */
#define VFS_RENAME_REPLACE_EXISTING  0x01

/* Share mode flags (compatible with Win32 FILE_SHARE_*) */
#define VFS_SHARE_READ   0x01
#define VFS_SHARE_WRITE  0x02
#define VFS_SHARE_DELETE 0x04

/* Per-file open handle tracking (for share-mode enforcement) */
#define VFS_MAX_HANDLES  4
#define VFS_MAX_LOCKS    4

/* Oplock types (Level 1/2 legacy, Batch/Filter deferred) */
#define VFS_OPLOCK_NONE      0
#define VFS_OPLOCK_LEVEL1    1   /* exclusive read+write cache */
#define VFS_OPLOCK_LEVEL2    2   /* shared read cache */

/* Byte-range lock entry */
typedef struct {
    uint64_t offset;
    uint64_t length;
    uint32_t owner_id;      /* opaque handle identifier */
    uint8_t  exclusive;     /* 1 = exclusive, 0 = shared */
    uint8_t  active;        /* 1 = slot in use */
} vfs_lock_t;

typedef struct {
    uint32_t access_mode;   /* VFS_SHARE_READ | VFS_SHARE_WRITE | VFS_SHARE_DELETE:
                             * what the open does, in share-mode bits */
    uint32_t share_mode;    /* VFS_SHARE_READ | VFS_SHARE_WRITE | VFS_SHARE_DELETE */
    uint8_t  active;        /* 1 = slot in use */
    uint8_t  owned;         /* 1 = its opener closes this exact slot
                             * (vfs_close_slot); a by-access close skips it */
} vfs_open_handle_t;

/* Forward declarations */
struct vfs_node;

/* Directory entry (filled by vfs_readdir_entry) */
/* File metadata (returned by vfs_stat) */
struct vfs_stat {
    uint64_t size;       /* file size in bytes */
    uint8_t  type;       /* VFS_FILE or VFS_DIRECTORY */
    uint32_t ctime;      /* creation time, Unix seconds; 0 when not kept */
    uint32_t mtime;      /* modification time */
    uint32_t atime;      /* access time */
    uint32_t blocks;     /* number of disk blocks used */
};

/* The widest 8.3 alias a directory entry carries, as UTF-8: eleven OEM
 * characters of up to three bytes each, the dot and the NUL. */
#define VFS_SHORT_NAME_MAX 38

/* One directory entry. A filesystem that reads the entry's metadata while
 * listing it (the inode, the directory record) hands it over in `st` and sets
 * `has_stat`, so a listing needs no node for every child; vfs_readdir_entry
 * clears `has_stat` and `no_file` before asking. `short_name` is the 8.3 alias the disk
 * stores for an entry whose long name differs from it, spelled as stored
 * (UTF-8, case kept), and empty otherwise; vfs_readdir_entry clears it. */
struct vfs_dirent {
    char     name[VFS_MAX_NAME];
    uint32_t inode;
    uint8_t  type;   /* VFS_FILE or VFS_DIRECTORY */
    uint8_t  has_stat;
    uint8_t  no_file;    /* nothing is behind the name: a crash kept it and not its file */
    struct vfs_stat st;
    char     short_name[VFS_SHORT_NAME_MAX];
};

/* Timestamp for set_times callback (NULL = don't change) */
typedef struct {
    uint32_t seconds;    /* Unix seconds, as NtSetInformationFile supplies them */
} filetime_t;

/* Filesystem driver operations -- implemented by each FS (IXFS, FAT32, etc.) */
/* What a volume says of itself (vfs_ops.volume_info). */
#define VFS_VOLINFO_SIZE        0x1u   /* fill the unit counts and geometry */
#define VFS_VOLINFO_UNSUPPORTED (-2)   /* vfs_volume_info: the volume has no such query */
#define VFS_FSNAME_MAX          16     /* file system name, ASCII, NUL included */
/* vfs_volume_info.fs_flags: the values of the Windows FILE_* attribute flags. */
#define VFS_FS_CASE_SENSITIVE   0x00000001u   /* names are matched exactly */
#define VFS_FS_CASE_PRESERVED   0x00000002u   /* names keep the case they were made with */
#define VFS_FS_UNICODE_ON_DISK  0x00000004u   /* names are stored as Unicode */
#define VFS_FS_READ_ONLY        0x00080000u   /* the volume refuses every change */
struct vfs_volume_info {
    uint64_t total_units;          /* allocation units the volume holds */
    uint64_t free_units;           /* of them free: an exact count, never a hint */
    uint32_t sectors_per_unit;
    uint32_t bytes_per_sector;     /* the device's logical sector */
    uint32_t serial;               /* 0 when the volume records none */
    uint64_t created_unix;         /* creation time, Unix seconds; 0 when none */
    uint32_t fs_flags;             /* VFS_FS_* (the Windows FILE_* values) */
    uint32_t max_component;        /* longest name component, in characters */
    uint8_t  supports_objects;     /* object identifiers on files */
    char     fs_name[VFS_FSNAME_MAX];
};

struct vfs_ops {
    int      (*open)(struct vfs_node *node, uint32_t flags);
    int      (*close)(struct vfs_node *node);
    int      (*read)(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
    /* As read, and the file does not note that it was read; NULL where a read notes nothing. */
    int      (*read_quiet)(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
    int      (*write)(struct vfs_node *node, uint32_t offset, uint32_t size, const uint8_t *buffer);
    struct vfs_node *(*finddir)(struct vfs_node *node, const char *name);
    int      (*create)(struct vfs_node *parent, const char *name, uint8_t type);
    int      (*unlink)(struct vfs_node *parent, const char *name);
    int      (*rename)(struct vfs_node *parent, const char *old_name,
                       const char *new_name, uint32_t flags);
    int      (*stat)(struct vfs_node *node, struct vfs_stat *st);
    int      (*truncate)(struct vfs_node *node, uint64_t new_size);
    int      (*mkdir)(struct vfs_node *parent, const char *name);
    int      (*rmdir)(struct vfs_node *parent, const char *name);
    int      (*set_attr)(struct vfs_node *node, uint32_t attributes);
    int      (*set_times)(struct vfs_node *node, const filetime_t *ctime,
                          const filetime_t *mtime, const filetime_t *atime);
    /* Optional: the times (NULL = unchanged) and the attributes (0 = unchanged) of
     * FileBasicInformation in one change, all of it or none. */
    int      (*set_basic)(struct vfs_node *node, const filetime_t *ctime, const filetime_t *mtime,
                          const filetime_t *atime, uint32_t attributes);
    int      (*flush)(struct vfs_node *node);
    /* The index-th entry of a directory, copied into the caller's storage
     * while the filesystem holds its own lock. VFS_DIR_ENTRY, VFS_DIR_END or
     * VFS_DIR_ERROR (the directory could not be read). The only way to list a
     * directory: no op hands out storage the filesystem owns. */
    int      (*readdir_entry)(struct vfs_node *node, uint32_t index,
                              struct vfs_dirent *out);
    /* A native overwrite or supersede of a file, as one step: refuse
     * (-VFS_OPEN_EACCES, nothing changed) when the file keeps VFS_ATTR_HIDDEN
     * or VFS_ATTR_SYSTEM the caller did not ask for, else truncate it to zero
     * and give it the attributes asked for with VFS_ATTR_ARCHIVE. Optional: a
     * filesystem without it is truncated. */
    int      (*replace)(struct vfs_node *node, uint32_t attributes);
    /* The last close deletes the file or empty directory this node has open, and
     * no other that has taken its name since. Optional: without it the close goes
     * through the parent's unlink or rmdir, by name. */
    int      (*delete_open)(struct vfs_node *node);
    /* Rename the file or directory this node has open, whatever else goes by its name.
     * Flags as `rename`. Optional: without it the rename goes through the parent, by name. */
    int      (*rename_open)(struct vfs_node *node, const char *new_name, uint32_t flags);
    /* The name of the file this node has open, copied into out[cap] under the
     * lock its rename writes it under, so a rename beside the copy gives the
     * old name or the new, never a mix. Optional: without it the node's name
     * is copied as it stands, for a filesystem that never renames an open
     * node in place. 0, or -1 when it does not fit or cannot be read. */
    int      (*name)(struct vfs_node *node, char *out, uint32_t cap);
    /* The label of the volume this node is on, as UTF-8 in out[cap], empty
     * when the volume has none. Optional: without it the label is empty. */
    int      (*volume_label)(struct vfs_node *node, char *out, uint32_t cap);
    /* The facts of the volume this node is on, read under the volume's lock.
     * `want` holds VFS_VOLINFO_* bits: sizes are filled only when
     * VFS_VOLINFO_SIZE is asked, because they may need a count of the volume.
     * Optional: without it vfs_volume_info answers VFS_VOLINFO_UNSUPPORTED.
     * 0, or -1 when the volume cannot be read. */
    int      (*volume_info)(struct vfs_node *node, struct vfs_volume_info *out, uint32_t want);
    /* Nonzero when readdir_entry fills vfs_dirent.short_name: a listing then
     * matches an expression against the 8.3 alias as well as the long name,
     * so the long name's length is not bounded by the expression. */
    uint32_t short_names;
    /* Make `name` in the directory `parent` and return the node made, which
     * holds one reference for the caller to drop, or NULL with *err
     * -VFS_OPEN_EEXIST (the name exists), -VFS_OPEN_EROFS or -1. The check
     * that the name is absent, the create and the reference are one step
     * under the driver's lock, so the node an open then opens is the one it
     * made, and no other create or unlink can take it in between. Optional:
     * without it an open creates by name and looks the name up again. */
    struct vfs_node *(*create_node)(struct vfs_node *parent, const char *name, uint8_t type, int *err);
    /* VFS_NAME_* for `name` in the directory `dir`: one pass over its listing
     * under one hold of the driver's lock. Optional: without it the entries
     * are asked for one at a time. */
    int      (*name_state)(struct vfs_node *dir, const char *name);
};

/* VFS node -- represents a file, directory, or mountpoint */
struct vfs_node {
    char             name[VFS_MAX_NAME];
    uint8_t          type;       /* VFS_FILE, VFS_DIRECTORY, VFS_MOUNTPOINT */
    uint32_t         inode;      /* inode number (FS-specific) */
    uint64_t         size;       /* file size in bytes */
    uint32_t         flags;      /* open flags */
    uint32_t         ref_count;  /* open reference count (>0 = in use) */
    struct vfs_ops  *ops;        /* filesystem operations */
    void            *fs_data;    /* filesystem-private data */
    struct vfs_node *parent;     /* parent directory */
    /* Share-mode enforcement */
    vfs_open_handle_t open_handles[VFS_MAX_HANDLES];
    uint8_t delete_on_close; /* 1 = an open with delete-on-close committed:
                              * delete when the last handle closes */
    uint8_t delete_disposition; /* 1 = FileDispositionInformation asked for
                                 * deletion; DeleteFile FALSE clears only this */
    /* Byte-range locks */
    vfs_lock_t       locks[VFS_MAX_LOCKS];
    /* Opportunistic locks */
    uint8_t          oplock_level;   /* VFS_OPLOCK_NONE/LEVEL1/LEVEL2 */
    uint32_t         oplock_owner;   /* owner_id of exclusive oplock holder */
    /* Every change to the file's bytes or size through the VFS (vfs_write,
     * vfs_append, vfs_truncate_node) holds this, so an append's choice of the
     * end and its write are one step against every other writer of the node.
     * Taken before any filesystem lock, never inside one. All-zero is an
     * unlocked mutex, so a node a filesystem zero-fills needs no init. */
    mutex_t          write_lock;
};

/* Filesystem driver descriptor -- registered by each FS implementation */
struct vfs_fs_driver {
    const char      *name;       /* "IXFS", "FAT32" */
    struct vfs_ops  *ops;        /* filesystem operations */
    void            *priv_data;  /* driver-private data */
};

/* --- VFS API --- */

/* Initialize the VFS */
void vfs_init(void);

/* Mount a filesystem driver at a drive letter ('A' through 'Z').
 * root_node is the root directory node of the mounted filesystem. */
int vfs_mount(char drive_letter, struct vfs_fs_driver *driver, struct vfs_node *root_node);

/* Unmount a drive letter */
int vfs_unmount(char drive_letter);

/* Copy the UTF-8 path in -> out folded by the compiled invariant fold, so two paths a
 * file system takes for one compare equal byte for byte. 0, or -1 with `out` empty when the
 * folded path does not fit. */
int vfs_path_fold(const char *in, char *out, uint32_t max);

/* Copy an absolute path in -> out with each component that exists spelled as its directory
 * lists it, so one file has one path whether it was named by its long name, its 8.3 alias
 * or in another case. A component that does not exist stays as it was typed. 0, or -1 with
 * `out` empty when the path does not fit. Reads the directories on the way. */
int vfs_path_true(const char *path, char *out, uint32_t max);

/* Open a file/directory by path (e.g. "C:\\Users\\file.txt"): the two
 * steps below, closed again if the commit fails. */
struct vfs_node *vfs_open(const char *path, uint32_t flags);

/* An open in two steps, so an opener that can still fail (a handle to make
 * and deliver) changes nothing it must undo. vfs_open_node checks the open,
 * reserves a share slot (*slot, -1 for a directory) and holds the node; it
 * truncates and marks nothing. vfs_commit_open then does what `flags` asks
 * that cannot be undone: VFS_O_TRUNC truncates, VFS_O_DELETE_ON_CLOSE makes
 * the file delete-pending, and a supersede's `slot` drops the delete it
 * reserved only to replace the file. A driver's open never sees
 * VFS_O_CREATE: the VFS creates, then opens. */
/* Why vfs_open_node refused an open (*err; 0 when it opened). */
#define VFS_OPEN_ENOENT        1   /* no such file, or no drive */
#define VFS_OPEN_EEXIST        2   /* VFS_O_EXCL: the name exists; VFS_O_NONDIR: a directory */
#define VFS_OPEN_EACCES        3   /* a truncate without write access, or an
                                    * overwrite of a hidden or system file
                                    * that does not ask for those bits */
#define VFS_OPEN_EDELETE       4   /* the file is delete-pending */
#define VFS_OPEN_ESHARE        5   /* another open's sharing refuses it */
#define VFS_OPEN_ENOSLOT       6   /* every share slot of the file is taken */
#define VFS_OPEN_EIO           7   /* the driver's create or open failed */
#define VFS_OPEN_ENOTDIR       9   /* VFS_O_DIRECTORY: the name is a file */
#define VFS_OPEN_EISDIR       10   /* VFS_O_NOTDIR: the name is a directory */
#define VFS_OPEN_EROFS         8   /* the volume is read-only: a driver's open
                                    * returns -VFS_OPEN_EROFS to say so */
/* *created (optional) is 1 when this open made the file, so it is new and
 * empty and a VFS_O_TRUNC has nothing to do; 0 when it found it. */
struct vfs_node *vfs_open_node(const char *path, uint32_t flags, int *slot, int *err, int *created);
/* 0, or -VFS_OPEN_EACCES when a replace found hidden or system bits the open
 * did not ask for (nothing changed), or -1 for any other failure. */
int vfs_commit_open(struct vfs_node *node, int slot, uint32_t flags);

/* Close one open. vfs_close_slot releases the exact share slot its open
 * reserved; vfs_close, which knows no slot, an entry with the node's last
 * open access. The last close of a delete-pending file unlinks it. */
int vfs_close_slot(struct vfs_node *node, int slot);
int vfs_close(struct vfs_node *node);

/* The VFS read and write operations take a 32-bit offset. A handle position
 * past it cannot be passed on: narrowing would wrap it to the file's start.
 * Callers refuse such a position instead. */
#define VFS_OP_OFFSET_MAX 0xFFFFFFFFull
static inline int vfs_offset_ok(uint64_t offset)
{
    return offset <= VFS_OP_OFFSET_MAX;
}

/* Read from an open file */
int vfs_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);

/* As vfs_read, and the time of the last read stays as it was (Linux's O_NOATIME). */
int vfs_read_quiet(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);

/* Write to an open file */
int vfs_write(struct vfs_node *node, uint32_t offset, uint32_t size, const uint8_t *buffer);

/* Results of vfs_readdir_entry. */
#define VFS_DIR_ENTRY   1
#define VFS_DIR_END     0
#define VFS_DIR_ERROR (-1)

/* The index-th entry of a directory, in the caller's own storage, so no other
 * enumeration can change it after the call. VFS_DIR_ENTRY, VFS_DIR_END past
 * the last entry, or VFS_DIR_ERROR when the directory could not be read (or
 * dir_node is not a directory with the readdir_entry op). */
int vfs_readdir_entry(struct vfs_node *dir_node, uint32_t index, struct vfs_dirent *out);

/* Whether a file or folder is at `path`, for a caller about to act on one
 * being missing: a failed open does not say. ABSENT only when the folder was
 * listed to its end without the name, or the name has no file behind it (a
 * file system whose folders have no checksum reads each until two reads agree);
 * UNKNOWN when some folder on the way could not be read. */
#define VFS_NAME_PRESENT  1
#define VFS_NAME_ABSENT   0
#define VFS_NAME_UNKNOWN (-1)
int vfs_name_state(const char *path);

/* The name of the file `node` has open, copied into out[cap] as the filesystem
 * holds it (see the `name` op). 0, or -1 when it does not fit. */
int vfs_node_name(struct vfs_node *node, char *out, uint32_t cap);

/* The label of the volume `node` is on, as UTF-8 in out[cap] (see the
 * `volume_label` op); empty when it has none. 0, or -1 on a failure. */
int vfs_volume_label(struct vfs_node *node, char *out, uint32_t cap);
/* The facts of the volume `node` is on, as vfs_ops.volume_info: 0, -1 when the
 * volume cannot be read, or VFS_VOLINFO_UNSUPPORTED. `out` is zeroed first. */
int vfs_volume_info(struct vfs_node *node, struct vfs_volume_info *out, uint32_t want);

/* Write at the end of an open file. Choosing the end and writing there are
 * one step against every other write, append and truncate of the same node
 * (its write_lock), so no other writer can move the end in between. On success *offset_out is where the
 * bytes went. Returns the byte count, -1 on a write failure, and
 * VFS_APPEND_TOO_FAR (no byte written) when the end is past
 * VFS_OP_OFFSET_MAX. */
#define VFS_APPEND_TOO_FAR (-2)
int vfs_append(struct vfs_node *node, uint32_t size, const uint8_t *buffer,
               uint64_t *offset_out);

/* One write request made of several writes, as one step against every other
 * write, append and truncate of the node: vfs_write_begin takes the node's
 * write_lock and returns the token vfs_write_end gives back; between them the
 * caller writes with vfs_write_held and may read node->size as the end of the
 * file. The lock is a mutex, so the caller may copy from user memory and take
 * a page fault while it holds it; it never holds a filesystem lock. */
int vfs_write_begin(struct vfs_node *node);
int vfs_write_held(struct vfs_node *node, uint32_t offset, uint32_t size,
                   const uint8_t *buffer);
void vfs_write_end(struct vfs_node *node, int held);

/* Flush an open file to stable storage. Returns 0 only when every cached
 * write reached the device AND the device cache was synced (FAT32:
 * scache_flush + blkdev_sync) -- the durability boundary for
 * write-then-flush protocols. A filesystem without a flush op is
 * write-through: success. */
int vfs_flush(struct vfs_node *node);

/* Set an open file's size, under the node's write_lock. 0, or -1 when the
 * filesystem has no truncate op or refused the size. */
int vfs_truncate_node(struct vfs_node *node, uint64_t new_size);

/* Find a named entry in a directory */
struct vfs_node *vfs_finddir(struct vfs_node *dir_node, const char *name);

/* Create a file or directory */
int vfs_create(const char *path, uint8_t type);

/* Delete a file or directory */
int vfs_unlink(const char *path);
/* Delete `name` in the directory `dir` the caller holds open, with no path
 * walk: a cleanup that lists a directory and deletes as it goes. Refuses an
 * open file and a name with a separator. 0 on success. */
int vfs_unlink_in(struct vfs_node *dir, const char *name);

/* vfs_unlink_in for a name read from a listing of `dir`: refused when the name opens an entry
 * spelled another way. A disk written elsewhere can list two names that differ only in case,
 * and the name of the second opens the first. */
int vfs_unlink_listed(struct vfs_node *dir, const char *name);
/* vfs_open(path, VFS_O_READ) for a clean-up that deletes what the directory holds: NULL
 * also when a part of `path` only matches another directory's 8.3 name, or when a
 * directory on the way cannot be read. */
struct vfs_node *vfs_open_listed(const char *path);
/* Make the directory `path` unless it is there: 0 when it then opens by its own name (as
 * vfs_open_listed) and can be listed, -1 otherwise. Its parent has to be one this has answered 0 for. */
int vfs_mkdir_listed(const char *path);

/* Rename a file or directory (both paths must be on the same drive) */
int vfs_rename(const char *old_path, const char *new_path);
int vfs_rename_ex(const char *old_path, const char *new_path, uint32_t flags);

/* Move the published file at `path` to `rotated`, dropping the older `rotated`
 * copy first. Never a replace-rename, so a crash mid-rotation keeps the data
 * under one name or both. 0 on success; on failure `path` keeps its data. */
int vfs_rotate(const char *path, const char *rotated);

/* Append one record to the log at `path`, creating it if absent. When `rotated`
 * is set and the record would take the log past `rotate_bytes`, the log rotates
 * first (vfs_rotate; a failed rotation appends past the limit). The record goes
 * at the log's current end. Returns the byte count written, or a negative value. */
int vfs_append_record(const char *path, const char *rotated, uint64_t rotate_bytes,
                      const uint8_t *rec, uint32_t len);

/* Get file/directory metadata without opening */
int vfs_stat(const char *path, struct vfs_stat *st);

/* Resize a file (truncate or extend) */
int vfs_truncate(const char *path, uint64_t new_size);

/* Get the root node of a mounted drive */
struct vfs_node *vfs_get_drive_root(char drive_letter);

/* Resolve a possibly-relative path against a working directory into a
 * canonical absolute path "X:\\a\\b".
 *   - Absolute input ("X:\\...")   : normalized in place (drive from input).
 *   - Root-relative ("\\foo")      : drive letter taken from cwd, path reset to root.
 *   - Relative ("foo\\bar", "..")  : joined onto cwd.
 * Normalizes separators (/ -> \\), collapses "." and empty components, applies
 * ".." by popping one component but never above the drive root, and rejects
 * anything that would overflow `out_size`. `cwd` MUST be a valid absolute path.
 * Returns 0 on success, -1 on invalid input / overflow. Pure and re-entrant
 * (no task state) -- the caller snapshots task->cwd under its lock first. */
int vfs_resolve_path(const char *cwd, const char *in, char *out, uint32_t out_size);

/* Reconstruct the full path from a vfs_node by walking parent pointers.
 * Output format: "X:\\dir\\file" (drive letter derived from mount table).
 * Returns bytes written (excluding NUL), or 0 on failure. */
uint32_t vfs_get_path_from_node(const struct vfs_node *node,
                                char *buf, uint32_t buf_size);

/* Check if a drive letter is mounted */
int vfs_is_mounted(char drive_letter);

/* Check share-mode compatibility for a new open.
 * Returns 0 if compatible, STATUS_SHARING_VIOLATION on conflict.
 * Called internally by vfs_open(); exposed for testing. */
int vfs_check_sharing(struct vfs_node *node, uint32_t access, uint32_t share);

/* --- Win32 feature-spoofing stubs --- */

/* Query the default stream info for a file (ADS stub).
 * Always returns 1 stream: "::$DATA" with length = file size.
 * Returns the number of streams (always 1). */
int vfs_query_streams(struct vfs_node *node, char *stream_name, uint32_t name_max,
                      uint64_t *stream_size);

/* Query the default security descriptor for a file.
 * Returns a pointer to a static self-relative SD (do not free).
 * out_size receives the SD byte size. */
const void *vfs_query_security(struct vfs_node *node, uint32_t *out_size);

/* Query reparse point status.
 * Returns STATUS_NOT_A_REPARSE_POINT for all non-reparse nodes. */
int vfs_query_reparse(struct vfs_node *node);

/* Oplock: request an opportunistic lock on a file.
 * Returns 0 on success, -1 if incompatible with current state. */
int vfs_request_oplock(struct vfs_node *node, uint32_t owner_id, uint8_t level);

/* Oplock: break existing oplock due to a conflicting open.
 * Called from vfs_open() before share-mode check. Downgrades Level 1 to
 * Level 2 or None depending on the new access mode. */
void vfs_break_oplock(struct vfs_node *node, uint32_t access);

/* Byte-range lock: acquire a lock on a file range.
 * Returns 0 on success, STATUS_FILE_LOCK_CONFLICT on conflict. */
int vfs_lock_file(struct vfs_node *node, uint32_t owner_id,
                  uint64_t offset, uint64_t length, int exclusive);

/* Byte-range unlock: release a lock matching owner + offset + length.
 * Returns 0 on success, -1 if no matching lock found. */
int vfs_unlock_file(struct vfs_node *node, uint32_t owner_id,
                    uint64_t offset, uint64_t length);
