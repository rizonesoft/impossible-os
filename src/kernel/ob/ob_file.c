/* ============================================================================
 * ob_file.c -- File object type: callbacks, handle-based open/read
 *
 * ObpFileType with VFS node wrapper and pipe support.
 * ============================================================================ */

#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob.h"
#include "kernel/fs/vfs.h"
#include "kernel/ipc/pipe.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"   /* kmalloc / kfree for FILE_OBJECT.path */

/* --- Callbacks ----------------------------------------------------------- */

/*
 * file_on_close -- called when the last handle to the file is closed.
 * Closes the underlying VFS node or pipe end.
 */
/* The file object's open, closed: its own share slot when it reserved one. */
static void ob_file_close_node(FILE_OBJECT *fo, struct vfs_node *node)
{
    if (fo->vfs_slotted)
        (void)vfs_close_slot(node, fo->vfs_slot);
    else
        (void)vfs_close(node);
}

#ifdef KERNEL_TESTS
static volatile uint32_t s_ob_file_close_calls;

uint32_t ob_file_test_close_count(void)
{
    return __atomic_load_n(&s_ob_file_close_calls, __ATOMIC_ACQUIRE);
}
#endif

static void file_on_close(void *body, uint32_t handle_count)
{
    FILE_OBJECT *fo = (FILE_OBJECT *)body;
    int pid;
    struct vfs_node *node;

    (void)handle_count;
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&s_ob_file_close_calls, 1u, __ATOMIC_ACQ_REL);
#endif

    /* Record close_pending before checking active_io (paired with ACQ_REL
     * decrement in ob_file_io_end). If an NtReadFile/NtWriteFile or legacy
     * ob_file_read/write is still active, do NOT block sys_wq on fo->pos_lock
     * and do NOT free the pipe slot yet -- ob_file_io_end schedules deferred
     * close once the last active I/O drains. */
    __atomic_store_n(&fo->close_pending, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&fo->active_io, __ATOMIC_ACQUIRE) != 0u)
        return;

    pid = __atomic_exchange_n(&fo->pipe_id, -1, __ATOMIC_ACQ_REL);
    if (pid >= 0)
        pipe_close(pid, fo->pipe_end);

    node = __atomic_exchange_n(&fo->vfs_node, NULL, __ATOMIC_ACQ_REL);
    if (node)
        ob_file_close_node(fo, node);
}

void ob_file_io_end(FILE_OBJECT *fo)
{
    if (!fo)
        return;
    if (__atomic_sub_fetch(&fo->active_io, 1u, __ATOMIC_ACQ_REL) == 0u &&
        __atomic_load_n(&fo->close_pending, __ATOMIC_ACQUIRE) != 0u) {
        /* Last active I/O drained after last handle closed: close the
         * underlying pipe/VFS node synchronously in this thread inside a
         * non-cancellable region (no workqueue, no allocation). */
        int pid;
        struct vfs_node *node;
        thread_cancel_disable();
        pid = __atomic_exchange_n(&fo->pipe_id, -1, __ATOMIC_ACQ_REL);
        if (pid >= 0)
            pipe_close(pid, fo->pipe_end);
        node = __atomic_exchange_n(&fo->vfs_node, NULL, __ATOMIC_ACQ_REL);
        if (node)
            ob_file_close_node(fo, node);
        thread_cancel_enable();
    }
}

FILE_OBJECT *ob_file_io_pin_handle(HANDLE_TABLE *ht, HANDLE fd,
                                   int want_pipe_end, uint32_t want_vfs_access)
{
    uint64_t pf;
    struct thread *cur_thr;
    HANDLE_TABLE_ENTRY *entry;
    void *body;
    FILE_OBJECT *fo;

    if (!ht)
        return (FILE_OBJECT *)0;

    pf = local_irq_save();
    cur_thr = thread_current();
    entry = ObpLookupHandle(ht, fd);
    body = entry ? entry->object : (void *)0;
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

void ob_file_io_unpin_handle(FILE_OBJECT *fo)
{
    uint64_t pf;
    struct thread *cur_thr;
    void *claimed;

    thread_cancel_disable();
    pf = local_irq_save();
    cur_thr = thread_current();
    claimed = cur_thr
        ? __atomic_exchange_n(&cur_thr->nt_io_pinned_file, (void *)0, __ATOMIC_ACQ_REL)
        : (void *)fo;
    local_irq_restore(pf);
    if (claimed) {
        ob_file_io_end((FILE_OBJECT *)claimed);
        ObDereferenceObject(claimed);
    }
    thread_cancel_enable();
}

/*
 * file_on_delete -- safety net when ref_count hits 0.
 * If the resource was never closed via on_close, close it here.
 */
static void file_on_delete(void *body)
{
    FILE_OBJECT *fo = (FILE_OBJECT *)body;
    int pid;
    struct vfs_node *node;

    pid = __atomic_exchange_n(&fo->pipe_id, -1, __ATOMIC_ACQ_REL);
    if (pid >= 0)
        pipe_close(pid, fo->pipe_end);

    node = __atomic_exchange_n(&fo->vfs_node, NULL, __ATOMIC_ACQ_REL);
    if (node)
        ob_file_close_node(fo, node);
    if (fo->path) {
        kfree(fo->path);
        fo->path = NULL;
    }
    if (fo->search_expr) {
        kfree(fo->search_expr);
        fo->search_expr = NULL;
    }
}

/* --- Type registration --------------------------------------------------- */

void ob_file_type_init(void)
{
    extern const OBJECT_TYPE *ObpFileType;

    ObpFileType = ob_create_type(&(OBJECT_TYPE){
        .name      = "File",
        .body_size = sizeof(FILE_OBJECT),
        .on_close  = file_on_close,
        .on_delete = file_on_delete,
        .on_open   = NULL,
        .on_parse  = NULL,   /* full on_parse dispatch lands with NT path parsing */
    });

    if (!ObpFileType)
        klog(LOG_ERROR, "ob", "Failed to register ObpFileType");
}

/* --- Handle-based file operations ---------------------------------------- */

#ifdef KERNEL_TESTS
static int s_file_test_fail_alloc;

void ob_file_test_fail_alloc(int on)
{
    __atomic_store_n(&s_file_test_fail_alloc, on ? 1 : 0, __ATOMIC_RELEASE);
}
#endif

HANDLE ob_file_open_uncommitted(const char *path, uint32_t access, FILE_OBJECT **fo_out, int *vfs_err,
                                 int *created_out)
{
    struct vfs_node *node;
    int slot, created;
    FILE_OBJECT *fo;
    HANDLE h;
    char kpath[VFS_MAX_PATH];
    uint32_t plen = 0;

    *fo_out = (FILE_OBJECT *)0;
    if (vfs_err)
        *vfs_err = 0;
    if (created_out)
        *created_out = 0;
    if (!path)
        return INVALID_HANDLE_VALUE;

    /* Snapshot the path ONCE into a bounded kernel buffer and use that same
     * snapshot for BOTH the VFS lookup and fo->path. A legacy SYS_OPENFILE
     * caller passes a raw user pointer; reading it twice (vfs_open, then the
     * fo->path copy) let a sibling thread mutate the buffer between reads so
     * fo->path could name a different (allowed) file than fo->vfs_node actually
     * opened -- an unveil provenance forge. The bound also caps the allocation
     * (an unbounded user path could otherwise exhaust the heap). Overlong ->
     * reject (VFS rejects overlong components anyway). */
    while (path[plen]) {
        if (plen >= VFS_MAX_PATH - 1)
            return INVALID_HANDLE_VALUE;
        kpath[plen] = path[plen];
        plen++;
    }
    kpath[plen] = '\0';

    /* Nothing is truncated or marked until the commit: every failure below
     * only releases what the open reserved. */
    node = vfs_open_node(kpath, access, &slot, vfs_err, &created);
    if (!node)
        return INVALID_HANDLE_VALUE;
    /* A file this open made is empty: the commit has nothing to truncate. */
    if (created)
        access &= ~VFS_O_TRUNC;

#ifdef KERNEL_TESTS
    if (__atomic_exchange_n(&s_file_test_fail_alloc, 0, __ATOMIC_ACQ_REL))
        fo = NULL;
    else
#endif
        fo = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo) {
        (void)vfs_close_slot(node, slot);
        return INVALID_HANDLE_VALUE;
    }

    fo->vfs_node = node;
    fo->vfs_slotted = 1;
    fo->vfs_slot = (int8_t)slot;
    fo->access   = access;
    fo->offset   = 0;
    mutex_init(&fo->pos_lock, "file_pos");
    mutex_init(&fo->dir_lock, "nt_dir_query");
    fo->pipe_id  = -1;
    fo->pipe_end = 0;
    fo->path_stale = 0;
    fo->search_expr = NULL;
    /* Retain the canonical open path (exact-length allocation, not an inline
     * VFS_MAX_PATH array -- that would charge every file object + pipe endpoint
     * 512 bytes on the shared kernel heap) for later unveil re-checks. NULL on
     * alloc failure -> setinfo unveil re-checks fail closed for a restricted
     * task, which is safe. The bounded snapshot above is the SAME bytes vfs_open
     * saw. */
    {
        fo->path = (char *)kmalloc(plen + 1);
        if (fo->path) {
            uint32_t i = 0;
            for (; i < plen; i++)
                fo->path[i] = kpath[i];
            fo->path[i] = '\0';
        }
    }

    /* A replace's attributes ride in the open flags for the VFS only: the
     * handle is granted the access the open asked for, never those bits. */
    h = ObpAllocateHandle(&task_current()->handle_table, fo,
                          access & ~(VFS_O_NTATTRS | VFS_O_ATTR_MASK), 0);
    if (h == INVALID_HANDLE_VALUE) {
        /* The creation ref's drop closes the open (on_delete). */
        ObDereferenceObject(fo);
        return INVALID_HANDLE_VALUE;
    }
    /* The creation ref is the caller's until it has committed. */
    *fo_out = fo;
    if (created_out)
        *created_out = created;
    return h;
}

int ob_file_commit(FILE_OBJECT *fo)
{
    return vfs_commit_open(fo->vfs_node, fo->vfs_slotted ? fo->vfs_slot : -1, fo->access);
}

HANDLE ob_create_file_handle(const char *path, uint32_t access)
{
    FILE_OBJECT *fo;
    HANDLE h = ob_file_open_uncommitted(path, access, &fo, (int *)0, (int *)0);

    if (h == INVALID_HANDLE_VALUE)
        return h;
    if (ob_file_commit(fo) != 0) {
        (void)ObpFreeHandle(&task_current()->handle_table, h);
        h = INVALID_HANDLE_VALUE;
    }
    ObDereferenceObject(fo);
    return h;
}

int ob_file_handle_may(const HANDLE_TABLE_ENTRY *entry, uint32_t access)
{
    return (entry->granted_access & ((const FILE_OBJECT *)entry->object)->access & access) == access;
}

int64_t ob_file_read(HANDLE_TABLE *ht, HANDLE h, void *buf, uint32_t size)
{
    FILE_OBJECT *fo;
    int bytes;

    if (!ht || !buf || size == 0)
        return -1;

    fo = ob_file_io_pin_handle(ht, h, PIPE_READ, VFS_O_READ);
    if (!fo)
        return -1;

    if (fo->pipe_id >= 0) {
        int32_t pid = __atomic_load_n(&fo->pipe_id, __ATOMIC_ACQUIRE);
        int64_t pbytes = (pid >= 0) ? (int64_t)pipe_read(pid, buf, size) : -1;
        ob_file_io_unpin_handle(fo);
        if (pbytes > 0)
            task_acct_note_read_io(task_current(), (uint64_t)pbytes);
        return pbytes;
    }

    mutex_lock(&fo->pos_lock);
    {
        struct vfs_node *node = __atomic_load_n(&fo->vfs_node, __ATOMIC_ACQUIRE);
        if (!node || !vfs_offset_ok(fo->offset)) {
            mutex_unlock(&fo->pos_lock);
            ob_file_io_unpin_handle(fo);
            return -1;
        }
        bytes = vfs_read(node, (uint32_t)fo->offset, size, (uint8_t *)buf);
        if (bytes > 0)
            fo->offset += (uint64_t)bytes;
    }
    mutex_unlock(&fo->pos_lock);
    ob_file_io_unpin_handle(fo);
    if (bytes > 0)
        task_acct_note_read_io(task_current(), (uint64_t)bytes);

    return (int64_t)bytes;
}

int64_t ob_file_write(HANDLE_TABLE *ht, HANDLE h, const void *buf, uint32_t size)
{
    FILE_OBJECT *fo;
    int64_t bytes;

    if (!ht || !buf || size == 0)
        return -1;

    fo = ob_file_io_pin_handle(ht, h, PIPE_WRITE, VFS_O_WRITE);
    if (!fo)
        return -1;

    if (fo->pipe_id >= 0) {
        int32_t pid = __atomic_load_n(&fo->pipe_id, __ATOMIC_ACQUIRE);
        int64_t pbytes = (pid >= 0) ? (int64_t)pipe_write(pid, buf, size) : -1;
        ob_file_io_unpin_handle(fo);
        if (pbytes > 0)
            task_acct_note_write_io(task_current(), (uint64_t)pbytes);
        return pbytes;
    }

    mutex_lock(&fo->pos_lock);
    {
        struct vfs_node *node = __atomic_load_n(&fo->vfs_node, __ATOMIC_ACQUIRE);
        if (!node || !vfs_offset_ok(fo->offset)) {
            mutex_unlock(&fo->pos_lock);
            ob_file_io_unpin_handle(fo);
            return -1;
        }
        bytes = (int64_t)vfs_write(node, (uint32_t)fo->offset, size,
                                   (const uint8_t *)buf);
        if (bytes > 0)
            fo->offset += (uint64_t)bytes;
    }
    mutex_unlock(&fo->pos_lock);
    ob_file_io_unpin_handle(fo);
    if (bytes > 0)
        task_acct_note_write_io(task_current(), (uint64_t)bytes);

    return bytes;
}

/* --- Pipe handle creation ------------------------------------------------ */

int ob_create_pipe_handles(HANDLE_TABLE *ht, HANDLE handles[2])
{
    int pipe_fds[2];
    FILE_OBJECT *fo_read, *fo_write;

    if (!ht || !handles)
        return -1;

    if (pipe_create(pipe_fds) < 0)
        return -1;

    /* Create read-end file object */
    fo_read = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo_read) {
        pipe_close(pipe_fds[0], PIPE_READ);
        pipe_close(pipe_fds[0], PIPE_WRITE);
        return -1;
    }
    fo_read->vfs_node = NULL;
    fo_read->access   = 0;
    fo_read->offset   = 0;
    mutex_init(&fo_read->pos_lock, "file_pos");
    mutex_init(&fo_read->dir_lock, "nt_dir_query");
    fo_read->pipe_id  = pipe_fds[0];
    fo_read->pipe_end = PIPE_READ;
    fo_read->path     = NULL;   /* pipes carry no path (ob_alloc does not zero) */
    fo_read->path_stale = 0;
    fo_read->search_expr = NULL;

    /* Create write-end file object */
    fo_write = (FILE_OBJECT *)ob_alloc_object(ObpFileType);
    if (!fo_write) {
        ObDereferenceObject(fo_read);  /* triggers pipe_close(read) */
        pipe_close(pipe_fds[1], PIPE_WRITE);
        return -1;
    }
    fo_write->vfs_node = NULL;
    fo_write->access   = 0;
    fo_write->offset   = 0;
    mutex_init(&fo_write->pos_lock, "file_pos");
    mutex_init(&fo_write->dir_lock, "nt_dir_query");
    fo_write->pipe_id  = pipe_fds[1];
    fo_write->pipe_end = PIPE_WRITE;
    fo_write->path     = NULL;   /* pipes carry no path (ob_alloc does not zero) */
    fo_write->path_stale = 0;
    fo_write->search_expr = NULL;

    /* Allocate handles */
    handles[0] = ObpAllocateHandle(ht, fo_read, 0, 0);
    handles[1] = ObpAllocateHandle(ht, fo_write, 0, 0);

    /* Drop creation refs */
    ObDereferenceObject(fo_read);
    ObDereferenceObject(fo_write);

    if (handles[0] == INVALID_HANDLE_VALUE || handles[1] == INVALID_HANDLE_VALUE) {
        if (handles[0] != INVALID_HANDLE_VALUE)
            ObpFreeHandle(ht, handles[0]);
        if (handles[1] != INVALID_HANDLE_VALUE)
            ObpFreeHandle(ht, handles[1]);
        return -1;
    }

    return 0;
}
