/* ============================================================================
 * ob_file.h -- File object type for the Object Manager
 *
 * FILE_OBJECT wraps a VFS node pointer with open-state fields (offset,
 * access flags).  Handle-based file I/O routes through these objects.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/ob/handle_table.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/workqueue.h"

/* Forward-declare VFS node (avoids pulling in the full VFS header) */
struct vfs_node;

/* --- FILE_OBJECT body ---------------------------------------------------- */

typedef struct file_object {
    struct vfs_node *vfs_node;   /* VFS node pointer (owned by VFS); NULL for pipes */
    uint32_t         access;     /* granted access flags */
    uint64_t         offset;     /* current file position, under pos_lock */
    mutex_t          pos_lock;   /* one transfer of a file at a time through this
                                  * object: the position is chosen, the bytes moved
                                  * and the new position published as one step, so
                                  * duplicated handles never share an offset. Taken
                                  * before the node's write_lock. */
    mutex_t          dir_lock;   /* one directory query at a time through this
                                  * object: the listing reads the disk, so a
                                  * query never waits on another object's */
    int32_t          pipe_id;    /* pipe index (-1 if not a pipe) */
    int32_t          pipe_end;   /* PIPE_READ (0) or PIPE_WRITE (1) */
    uint32_t         dir_enum_index;  /* directory enumeration cursor (S27) */
    uint8_t          path_stale;   /* 1 after a rename via this handle: `path` no
                                    * longer names the file, so path-mutating
                                    * setinfo fails closed under unveil until the
                                    * node-shared canonical path lands (TODO-12 s13) */
    uint8_t          vfs_slotted; /* 1: closes the exact share slot vfs_slot */
    int8_t           vfs_slot;    /* the VFS share slot its open reserved (-1: none) */
    uint8_t          _stale_pad[1];
    char            *path;       /* canonical open path (kmalloc'd, exact length),
                                  * authoritative for unveil re-checks on an open
                                  * handle (vfs_node parent chains are unreliable on
                                  * IXFS/FAT32); NULL for pipes / on alloc failure.
                                  * Freed in file_on_delete. */
    char            *search_expr; /* NtQueryDirectoryFile expression of the handle's
                                   * first query (kmalloc'd, upper case, "*" for
                                   * all); set once by compare-and-swap from NULL,
                                   * freed in file_on_delete. */
    work_item_t      close_work;  /* caller-owned sys_wq item for cancellation-safe
                                   * last-handle close (zero kmalloc, zero pool node) */
    event_t          close_done;  /* signaled by sys_wq once file_on_close finishes */
    uint32_t         active_io;   /* count of in-flight NtReadFile/NtWriteFile ops */
    uint8_t          close_queued;/* atomic 0->1 guard against double-enqueue */
    uint8_t          close_pending;/* 1 once last handle closed; defers close until active_io==0 */
} FILE_OBJECT;

/* Shared helper: schedule FILE_OBJECT's embedded close_work on sys_wq when the
 * last active I/O drains after close_pending was set. */
void ob_file_schedule_deferred_close(FILE_OBJECT *fo);
void ob_file_io_end(FILE_OBJECT *fo);

/* Shared cancellation-safe file I/O pin/unpin used by BOTH NtReadFile/NtWriteFile
 * and legacy ob_file_read/ob_file_write (SYS_READHANDLE/SYS_WRITEHANDLE). */
FILE_OBJECT *ob_file_io_pin_handle(HANDLE_TABLE *ht, HANDLE fd,
                                   int want_pipe_end, uint32_t want_vfs_access);
void ob_file_io_unpin_handle(FILE_OBJECT *fo);

#ifdef KERNEL_TESTS
uint32_t ob_file_test_close_count(void);
#endif

/* --- API ----------------------------------------------------------------- */

/*
 * ob_file_type_init -- register ObpFileType with proper body size and callbacks.
 * Called from ob_init() during boot_phase2.
 */
void ob_file_type_init(void);

/*
 * ob_create_file_handle -- open a file by path and return a process HANDLE.
 *
 * Calls vfs_open(), wraps the result in a FILE_OBJECT, and allocates a
 * handle in the current task's handle table.
 * Returns INVALID_HANDLE_VALUE on failure.
 */
HANDLE ob_create_file_handle(const char *path, uint32_t access);

/* ob_create_file_handle in two steps, for a caller that must deliver the
 * handle before the open may change the file. ob_file_open_uncommitted makes
 * the handle with nothing truncated or marked, and keeps a reference on the
 * object for the caller (*fo). ob_file_commit then truncates or marks
 * delete-pending as the open asked. Either way the caller drops *fo's
 * reference with ObDereferenceObject, after freeing the handle if the
 * delivery or the commit failed. *vfs_err (optional) is the VFS_OPEN_E*
 * reason when the VFS refused the open, 0 when it failed for want of an
 * object or a handle. */
HANDLE ob_file_open_uncommitted(const char *path, uint32_t access, FILE_OBJECT **fo, int *vfs_err,
                                 int *created);
int ob_file_commit(FILE_OBJECT *fo);
#ifdef KERNEL_TESTS
/* The next file object allocation of an open fails (on != 0), once. */
void ob_file_test_fail_alloc(int on);
#endif

/* A handle to a file may do (VFS_O_READ, VFS_O_WRITE) what both it and the open
 * it came from may: a duplicate can have been given less. */
int ob_file_handle_may(const HANDLE_TABLE_ENTRY *entry, uint32_t access);

/*
 * ob_file_read -- read from a file handle, advancing the file offset.
 *
 * Returns bytes read, or -1 on error (bad handle, type mismatch, etc.).
 */
int64_t ob_file_read(HANDLE_TABLE *ht, HANDLE h, void *buf, uint32_t size);

/*
 * ob_file_write -- write to a file handle (pipes only for now).
 *
 * Returns bytes written, or -1 on error.
 */
int64_t ob_file_write(HANDLE_TABLE *ht, HANDLE h, const void *buf, uint32_t size);

/*
 * ob_create_pipe_handles -- create a pipe and return two HANDLEs.
 *
 * handles[0] = read end, handles[1] = write end.
 * Returns 0 on success, -1 on failure.
 */
int ob_create_pipe_handles(HANDLE_TABLE *ht, HANDLE handles[2]);
