/* ============================================================================
 * handle_table.c -- Per-process handle table
 *
 * HANDLE values = slot_index * 4 (low 2 bits reserved for future use).
 * The table grows by doubling on demand, bounded by the per-process quota
 * (handle_limit) and the hard HANDLE_TABLE_ABSOLUTE_MAX ceiling (S14).
 * ============================================================================ */

#include "kernel/ob/handle_table.h"
#include "kernel/tunables.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_callback.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/ob_trace.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/sched/workqueue.h"
#include "kernel/sched/spinlock.h"
#include "kernel/nt/nt_types.h"
#include "kernel/security/generic_mapping.h"

extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);

/* Private attribute bit marking a handle slot reserved by an in-flight
 * constructor. entry->object stays NULL until ObpCommitReservedHandle commits
 * the slot, so EVERY direct table reader (including ob_section.c) naturally
 * skips it without any non-NULL sentinel dereference hazard. */
#define OBJ_SLOT_RESERVED 0x80000000u

/* Free the entry array with the SAME allocator that produced it. The array is
 * kmalloc'd while its byte size fits in a frame and pmm_alloc_contiguous'd once
 * it grows past that (see handle_table_grow). Freeing a PMM-backed array with
 * kfree corrupts the heap, so the free path must branch on the size the same
 * way the alloc path did. NULL entries is a no-op. */
static void handle_table_free_entries(HANDLE_TABLE_ENTRY *entries,
                                      uint32_t capacity)
{
    size_t sz = (size_t)capacity * sizeof(HANDLE_TABLE_ENTRY);

    if (!entries)
        return;

    if (sz <= PMM_FRAME_SIZE) {
        kfree(entries);
    } else {
        uint64_t frames = (sz + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
        for (uint64_t i = 0; i < frames; i++)
            pmm_free_frame(mm_hhdm_to_phys(entries) + i * PMM_FRAME_SIZE);
    }
}

/* --- ob_handle_table_init ------------------------------------------------ */

int ob_handle_table_init(HANDLE_TABLE *table)
{
    size_t sz = HANDLE_TABLE_INIT_CAP * sizeof(HANDLE_TABLE_ENTRY);

    table->entries = (HANDLE_TABLE_ENTRY *)kmalloc(sz);
    if (!table->entries)
        return -1;

    memset(table->entries, 0, sz);
    table->capacity = HANDLE_TABLE_INIT_CAP;
    table->count = 0;
    /* Per-process handle limit is operator-tunable (handle.quota_default);
     * falls back to the compiled default before the registry is up. */
    table->handle_limit = (uint32_t)kernel_tunable_get_u64(
        "handle.quota_default", HANDLE_TABLE_DEFAULT_LIMIT);
    table->quota_warned = 0;
    return 0;
}

/* --- ob_handle_table_destroy --------------------------------------------- */

void ob_handle_table_destroy(HANDLE_TABLE *table)
{
    uint32_t i;

    if (!table->entries)
        return;

    /* Close every open handle. Process rundown force-closes regardless of
     * OBJ_PROTECT_CLOSE: that attribute only guards an explicit NtClose, never
     * teardown of the owning process (Windows ObKillProcess semantics). Clear
     * the protect bit before ObpFreeHandle so it does not reject the entry
     * (leaving the object ref, handle count, and on_close -- e.g. vfs_close's
     * share-mode + delete-on-close release -- unrun while the array is freed). */
    for (i = 0; i < table->capacity; i++) {
        if (!table->entries[i].object &&
            (table->entries[i].attributes & OBJ_SLOT_RESERVED)) {
            table->entries[i].attributes = 0;
            table->entries[i].granted_access = 0;
            if (table->count > 0)
                table->count--;
            continue;
        }
        if (table->entries[i].object) {
            HANDLE h = (HANDLE)(i * 4);
            table->entries[i].attributes &= ~OBJ_PROTECT_CLOSE;
            ObpFreeHandle(table, h);
        }
    }

    handle_table_free_entries(table->entries, table->capacity);
    table->entries = NULL;
    table->capacity = 0;
    table->count = 0;
}

/* --- grow ---------------------------------------------------------------- */

static int handle_table_grow(HANDLE_TABLE *table)
{
    uint32_t new_cap = table->capacity * 2;
    size_t new_sz;
    HANDLE_TABLE_ENTRY *new_entries;

    /* S14: the per-process quota (handle_limit) governs table size -- not a fixed
     * array cap. The capacity ceiling is the slots that quota needs: handle_limit
     * handles plus the reserved slot 0 (so a quota of N is fully reachable, incl.
     * N == ABSOLUTE_MAX), bounded by the hard kernel ceiling for unlimited tables.
     * Clamping the final growth to that ceiling (instead of blindly doubling)
     * avoids requesting a 2x-oversized contiguous run that pmm_alloc_contiguous
     * could fail below quota. Replaces the old fixed 4096 cap that made the 16384
     * default (and the 1M absolute max) unreachable. */
    uint32_t cap_ceiling = (table->handle_limit > 0)
                           ? table->handle_limit + 1u
                           : HANDLE_TABLE_ABSOLUTE_MAX + 1u;
    if (table->capacity >= cap_ceiling)
        return -1;
    if (new_cap > cap_ceiling)
        new_cap = cap_ceiling;

    new_sz = new_cap * sizeof(HANDLE_TABLE_ENTRY);

    if (new_sz <= PMM_FRAME_SIZE) {
        new_entries = (HANDLE_TABLE_ENTRY *)kmalloc(new_sz);
    } else {
        uint64_t frames = (new_sz + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
        uintptr_t phys = pmm_alloc_contiguous(frames);
        new_entries = phys ? (HANDLE_TABLE_ENTRY *)mm_phys_to_hhdm(phys) : NULL;
    }

    if (!new_entries)
        return -1;

    /* Revalidate capacity under local_irq_save and publish the replacement
     * array BEFORE freeing the old backing store so a concurrent grower can
     * never cause memcpy overflow or memset underflow. */
    {
        uint64_t gf = local_irq_save();
        HANDLE_TABLE_ENTRY *old_entries = table->entries;
        uint32_t old_cap = table->capacity;
        if (!old_entries || old_cap >= new_cap) {
            local_irq_restore(gf);
            handle_table_free_entries(new_entries, new_cap);
            return old_entries ? 0 : -1;
        }
        memcpy(new_entries, old_entries,
               old_cap * sizeof(HANDLE_TABLE_ENTRY));
        memset(&new_entries[old_cap], 0,
               (new_cap - old_cap) * sizeof(HANDLE_TABLE_ENTRY));
        table->entries = new_entries;
        table->capacity = new_cap;
        handle_table_free_entries(old_entries, old_cap);
        local_irq_restore(gf);
    }
    return 0;
}

uint32_t ObpMapGenericAccess(const OBJECT_TYPE *type, uint32_t access)
{
    const GENERIC_MAPPING *m = type ? type->generic : NULL;
    uint32_t mapped;

    if (!m)
        return access;
    mapped = access & ~(uint32_t)(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL |
                                  MAXIMUM_ALLOWED);
    if (access & (GENERIC_ALL | MAXIMUM_ALLOWED))
        mapped |= m->GenericAll;
    if (access & GENERIC_READ)
        mapped |= m->GenericRead;
    if (access & GENERIC_WRITE)
        mapped |= m->GenericWrite;
    if (access & GENERIC_EXECUTE)
        mapped |= m->GenericExecute;
    return mapped;
}

/* --- ObpAllocateHandle --------------------------------------------------- */

/* Shared publication + ref/handle accounting + trace for both ordinary
 * ObpAllocateHandle and ObpCommitReservedHandle. Caller holds local IRQs
 * masked while updating the slot entry, then restores before post-callbacks. */
static void handle_table_publish_entry_locked(HANDLE_TABLE *table, uint32_t idx,
                                              void *object, uint32_t access,
                                              uint32_t attrs,
                                              OBJECT_HEADER **out_hdr)
{
    OBJECT_HEADER *hdr = OB_HEADER_FROM_BODY(object);
    OBJECT_TYPE *mtype;
    struct task *cur;

    ObReferenceObject(object);
    hdr->handle_count++;
    mtype = ob_type_stats_slot(hdr->type);
    if (mtype) {
        int32_t cur_h = atomic_add_fetch_relaxed(&mtype->total_handles, 1);
        ob_stat_lift_peak(&mtype->peak_handles, cur_h);
    }

    table->entries[idx].object         = object;
    table->entries[idx].granted_access = access;
    table->entries[idx].attributes     = attrs & ~OBJ_SLOT_RESERVED;

    cur = task_current();
    if (cur)
        cur->total_handles_created++;
    if (g_ob_handle_trace) {
        klog(LOG_DEBUG, "ob", "HANDLE CREATE PID=%u H=0x%x obj=%p type=%s",
             cur ? (uint64_t)cur->pid : 0,
             ((uint64_t)idx * 4), object,
             hdr->type && hdr->type->name ? hdr->type->name : "?");
    }
    if (out_hdr)
        *out_hdr = hdr;
}

static HANDLE obp_allocate_handle_inner(HANDLE_TABLE *table, void *object,
                                        uint32_t access, uint32_t attrs,
                                        int fire_create_cb)
{
    uint32_t i;
    OBJECT_HEADER *hdr;
    uint64_t pf;

    if (!table->entries || !object)
        return INVALID_HANDLE_VALUE;

    hdr = OB_HEADER_FROM_BODY(object);
    access = ObpMapGenericAccess(hdr->type, access);
    if (fire_create_cb && hdr->type) {
        if (ob_invoke_pre_callbacks(OB_OPERATION_HANDLE_CREATE,
                                    object, hdr->type, &access) != 0)
            return INVALID_HANDLE_VALUE;
    }

    if (hdr->security && hdr->type && hdr->type->on_open) {
        if (hdr->type->on_open(object, access) != 0)
            return INVALID_HANDLE_VALUE;
    }

    pf = local_irq_save();
    if (!table->entries) {
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }

    if (table->handle_limit > 0 && table->count >= table->handle_limit) {
        if (!table->quota_warned) {
            struct task *cur = task_current();
            klog(LOG_WARN, "ob", "PID %u handle quota exhausted (%u/%u)",
                 cur ? (uint64_t)cur->pid : 0,
                 (uint64_t)table->count, (uint64_t)table->handle_limit);
            table->quota_warned = 1;
        }
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }

    for (i = 1; i < table->capacity; i++) {
        if (!table->entries[i].object &&
            !(table->entries[i].attributes & OBJ_SLOT_RESERVED))
            goto found;
    }

    if (handle_table_grow(table) < 0) {
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }

    for (i = 1; i < table->capacity; i++) {
        if (!table->entries[i].object &&
            !(table->entries[i].attributes & OBJ_SLOT_RESERVED))
            goto found;
    }
    local_irq_restore(pf);
    return INVALID_HANDLE_VALUE;

found:
    table->count++;
    handle_table_publish_entry_locked(table, i, object, access, attrs, &hdr);
    local_irq_restore(pf);

    if (fire_create_cb && hdr->type)
        ob_invoke_post_callbacks(OB_OPERATION_HANDLE_CREATE,
                                 object, hdr->type, access);

    return (HANDLE)(i * 4);
}

HANDLE ObpAllocateHandle(HANDLE_TABLE *table, void *object,
                         uint32_t access, uint32_t attrs)
{
    return obp_allocate_handle_inner(table, object, access, attrs,
                                     /* fire_create_cb */ 1);
}

HANDLE ObpAllocateHandleNoCreateCb(HANDLE_TABLE *table, void *object,
                                   uint32_t access, uint32_t attrs)
{
    return obp_allocate_handle_inner(table, object, access, attrs,
                                     /* fire_create_cb */ 0);
}

/* --- ObpFreeHandle ------------------------------------------------------- */

/* Refcounted async file-close request executed on the live, uncancellable
 * sys_wq kernel worker thread. Keeps potentially blocking IXFS/VFS close
 * operations out of cancellable user threads and out of TASK_DEAD retirement:
 *   - Caller holds 1 ref (registered in cur_thr->pending_close_req) and waits
 *     on req->done so normal uncancelled NtClose remains synchronous.
 *   - sys_wq holds 1 ref, runs on_close + ObDereferenceObject to completion
 *     exactly once, signals req->done, and drops its ref.
 *   - If a sibling terminates the caller mid-wait, sched_thread_cleanup_wait_state
 *     calls obp_release_pending_close_req (non-blocking ref drop only). */
struct ob_async_close_req {
    void    *body;
    uint8_t  was_last;
    event_t  done;
    uint32_t refs;
};

static void ob_async_close_req_drop(struct ob_async_close_req *req)
{
    if (!req)
        return;
    if (__atomic_sub_fetch(&req->refs, 1u, __ATOMIC_ACQ_REL) == 0u)
        kfree(req);
}

void obp_release_pending_close_req(void *req_ptr)
{
    ob_async_close_req_drop((struct ob_async_close_req *)req_ptr);
}

static void ob_async_close_worker(void *arg)
{
    struct ob_async_close_req *req = (struct ob_async_close_req *)arg;
    void *body = req->body;
    OBJECT_HEADER *hdr = OB_HEADER_FROM_BODY(body);

    if (req->was_last && hdr->type && hdr->type->on_close)
        hdr->type->on_close(body, 0);
    ObDereferenceObject(body);
    event_set(&req->done);
    ob_async_close_req_drop(req);
}

int ObpFreeHandle(HANDLE_TABLE *table, HANDLE handle)
{
    uint32_t idx;
    HANDLE_TABLE_ENTRY *entry;
    OBJECT_HEADER *hdr;
    void *body;
    struct ob_async_close_req *prealloc_req = NULL;

    if (handle < 0 || !table->entries)
        return -1;

    /* Reject non-canonical handles: low 2 bits are reserved and must be zero,
     * else handle/4 aliases a real slot (see ObpLookupHandle). */
    if (handle & 3)
        return -1;

    idx = (uint32_t)handle / 4;
    for (;;) {
        uint64_t pf = local_irq_save();
        struct task *cur = task_current();
        struct thread *cur_thr = thread_current();
        int was_last = 0;
        int is_file;
        int on_sys_wq;

        if (!table->entries || idx >= table->capacity) {
            local_irq_restore(pf);
            if (prealloc_req)
                kfree(prealloc_req);
            return -1;
        }
        entry = &table->entries[idx];
        if (!entry->object) {
            local_irq_restore(pf);
            if (prealloc_req)
                kfree(prealloc_req);
            return -1;
        }
        if (entry->attributes & OBJ_PROTECT_CLOSE) {
            local_irq_restore(pf);
            if (prealloc_req)
                kfree(prealloc_req);
            return -1;
        }
        body = entry->object;
        hdr = OB_HEADER_FROM_BODY(body);
        is_file = (ObpFileType && hdr->type == ObpFileType);
        on_sys_wq = (sys_wq && cur && cur->pid == (uint32_t)sys_wq->worker_pid);

        /* Preallocate async close request outside local_irq_save for file
         * handles closed by cancellable threads (avoids kmalloc with IRQs off). */
        if (is_file && sys_wq && !on_sys_wq && !prealloc_req) {
            local_irq_restore(pf);
            prealloc_req = (struct ob_async_close_req *)kmalloc(sizeof(*prealloc_req));
            if (prealloc_req)
                continue;
            /* OOM fallback: re-enter and close inline (ob_file.c is exact-once). */
            pf = local_irq_save();
            cur = task_current();
            cur_thr = thread_current();
            if (!table->entries || idx >= table->capacity) {
                local_irq_restore(pf);
                return -1;
            }
            entry = &table->entries[idx];
            if (!entry->object || (entry->attributes & OBJ_PROTECT_CLOSE)) {
                local_irq_restore(pf);
                return -1;
            }
            body = entry->object;
            hdr = OB_HEADER_FROM_BODY(body);
            is_file = (ObpFileType && hdr->type == ObpFileType);
            on_sys_wq = (sys_wq && cur && cur->pid == (uint32_t)sys_wq->worker_pid);
        }

        /* Handle event tracing (S15) */
        if (g_ob_handle_trace) {
            klog(LOG_DEBUG, "ob", "HANDLE FREE PID=%u H=0x%x obj=%p type=%s",
                 cur ? (uint64_t)cur->pid : 0,
                 (uint64_t)handle, body,
                 hdr->type && hdr->type->name ? hdr->type->name : "?");
        }

        /* Detach slot and update handle_count / type stats indivisibly under
         * local_irq_save(). */
        entry->object = NULL;
        entry->granted_access = 0;
        entry->attributes = 0;
        table->count--;
        if (table->count < table->handle_limit)
            table->quota_warned = 0;

        if (hdr->handle_count > 0)
            hdr->handle_count--;
        was_last = (hdr->handle_count == 0);

        {
            OBJECT_TYPE *mtype = ob_type_stats_slot(hdr->type);
            if (mtype)
                atomic_sub_fetch_relaxed(&mtype->total_handles, 1);
        }

        if (is_file) {
            /* File close may block on IXFS vol_mutex. Transfer ownership to the
             * live, uncancellable sys_wq worker BEFORE restoring interrupts so
             * sibling termination can neither discard nor double-run the close
             * and TASK_DEAD retirement never blocks. */
            if (sys_wq && !on_sys_wq && prealloc_req) {
                struct ob_async_close_req *req = prealloc_req;
                prealloc_req = NULL;
                req->body = body;
                req->was_last = (uint8_t)was_last;
                event_init(&req->done, "ob_close", EVENT_MANUAL_RESET, 0);
                req->refs = 2u;
                if (workqueue_enqueue(sys_wq, ob_async_close_worker, req) == 0) {
                    if (cur_thr)
                        __atomic_store_n(&cur_thr->pending_close_req, req, __ATOMIC_RELEASE);
                    local_irq_restore(pf);
                    event_wait(&req->done);
                    pf = local_irq_save();
                    {
                        void *claimed = cur_thr
                            ? __atomic_exchange_n(&cur_thr->pending_close_req,
                                                  (void *)0, __ATOMIC_ACQ_REL)
                            : (void *)req;
                        if (claimed)
                            ob_async_close_req_drop((struct ob_async_close_req *)claimed);
                    }
                    local_irq_restore(pf);
                    return 0;
                }
                /* Queue full fallback: free req after restoring IRQs and close inline. */
                local_irq_restore(pf);
                kfree(req);
                if (was_last && hdr->type && hdr->type->on_close)
                    hdr->type->on_close(body, 0);
                ObDereferenceObject(body);
                return 0;
            }
            /* Running on sys_wq itself (uncancellable) or early boot before sys_wq. */
            local_irq_restore(pf);
            if (prealloc_req)
                kfree(prealloc_req);
            if (was_last && hdr->type && hdr->type->on_close)
                hdr->type->on_close(body, 0);
            ObDereferenceObject(body);
            return 0;
        }

        /* Non-file objects (jobs, timers, mutexes, events, sections, etc.):
         * on_close and on_delete are non-blocking, so keep local_irq_save()
         * held through on_close, ObDereferenceObject, and any deferred
         * KILL_ON_JOB_CLOSE process exit (single non-yielding transition via
         * task_exit_from_fault, never publishing TASK_DEAD early). */
        if (was_last && hdr->type && hdr->type->on_close)
            hdr->type->on_close(body, 0);
        ObDereferenceObject(body);
        if (cur && cur->job_self_exit_pending) {
            int32_t code = cur->job_self_exit_code;
            cur->job_self_exit_pending = 0;
            if (prealloc_req)
                kfree(prealloc_req);
            task_exit_from_fault(code); /* non-logging, enters CLI directly, never returns */
        }
        local_irq_restore(pf);
        if (prealloc_req)
            kfree(prealloc_req);
        return 0;
    }
}

/* --- ObpLookupHandle ----------------------------------------------------- */

HANDLE_TABLE_ENTRY *ObpLookupHandle(HANDLE_TABLE *table, HANDLE handle)
{
    uint32_t idx;

    /* Pseudo-handles are resolved by the caller (syscall layer) */
    if (handle < 0)
        return NULL;

    /* HANDLE values are slot_index * 4 -- the low 2 bits are reserved and MUST
     * be zero. Without this check a non-canonical handle (e.g. 0x5) divides down
     * to the same slot index as a real handle (0x4) and aliases it. */
    if (handle & 3)
        return NULL;

    if (!table->entries)
        return NULL;

    idx = (uint32_t)handle / 4;
    if (idx >= table->capacity)
        return NULL;

    if (!table->entries[idx].object)
        return NULL;

    return &table->entries[idx];
}

void *ObpPinEntryBySlot(HANDLE_TABLE *table, uint32_t slot,
                        const struct object_type *expected_type)
{
    uint64_t pf;
    void *obj = NULL;

    if (!table)
        return NULL;

    pf = local_irq_save();
    if (table->entries && slot < table->capacity) {
        void *cand = table->entries[slot].object;
        if (cand) {
            OBJECT_HEADER *hdr = OB_HEADER_FROM_BODY(cand);
            if ((!expected_type || hdr->type == expected_type) &&
                ObReferenceObjectSafe(cand) == 0) {
                obj = cand;
            }
        }
    }
    local_irq_restore(pf);
    return obj;
}

HANDLE ObpReserveHandleSlot(HANDLE_TABLE *table, void *object, uint32_t access)
{
    uint64_t pf;
    uint32_t i;
    OBJECT_HEADER *hdr;

    if (!table || !table->entries || !object)
        return INVALID_HANDLE_VALUE;

    /* Run ordinary HANDLE_CREATE pre-callbacks and on_open BEFORE reserving
     * the slot or creating the child process, preserving filtered access. */
    hdr = OB_HEADER_FROM_BODY(object);
    access = ObpMapGenericAccess(hdr->type, access);
    if (hdr->type) {
        if (ob_invoke_pre_callbacks(OB_OPERATION_HANDLE_CREATE,
                                    object, hdr->type, &access) != 0)
            return INVALID_HANDLE_VALUE;
        if (hdr->security && hdr->type->on_open &&
            hdr->type->on_open(object, access) != 0)
            return INVALID_HANDLE_VALUE;
    }

    pf = local_irq_save();
    if (!table->entries) {
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }
    if (table->handle_limit > 0 && table->count >= table->handle_limit) {
        if (!table->quota_warned) {
            struct task *cur = task_current();
            klog(LOG_WARN, "ob", "PID %u handle quota exhausted (%u/%u)",
                 cur ? (uint64_t)cur->pid : 0,
                 (uint64_t)table->count, (uint64_t)table->handle_limit);
            table->quota_warned = 1;
        }
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }

    for (i = 1; i < table->capacity; i++) {
        if (!table->entries[i].object &&
            !(table->entries[i].attributes & OBJ_SLOT_RESERVED))
            goto found;
    }

    if (handle_table_grow(table) < 0) {
        local_irq_restore(pf);
        return INVALID_HANDLE_VALUE;
    }
    for (i = 1; i < table->capacity; i++) {
        if (!table->entries[i].object &&
            !(table->entries[i].attributes & OBJ_SLOT_RESERVED))
            goto found;
    }
    local_irq_restore(pf);
    return INVALID_HANDLE_VALUE;

found:
    /* Keep object == NULL so every direct table reader ignores the slot. */
    table->entries[i].object         = NULL;
    table->entries[i].granted_access = access;
    table->entries[i].attributes     = OBJ_SLOT_RESERVED;
    table->count++;
    local_irq_restore(pf);
    return (HANDLE)(i * 4);
}

void ObpCommitReservedHandle(HANDLE_TABLE *table, HANDLE handle, void *object,
                             uint32_t attrs)
{
    uint64_t pf;
    uint32_t idx;
    uint32_t access = 0;
    OBJECT_HEADER *hdr = NULL;
    int committed = 0;

    if (!table || !table->entries || !object || handle < 0 || (handle & 3))
        return;

    pf = local_irq_save();
    idx = (uint32_t)handle / 4;
    if (table->entries && idx < table->capacity &&
        !table->entries[idx].object &&
        (table->entries[idx].attributes & OBJ_SLOT_RESERVED)) {
        access = table->entries[idx].granted_access;
        handle_table_publish_entry_locked(table, idx, object, access, attrs, &hdr);
        committed = 1;
    }
    local_irq_restore(pf);

    if (committed && hdr && hdr->type)
        ob_invoke_post_callbacks(OB_OPERATION_HANDLE_CREATE,
                                 object, hdr->type, access);
}

void ObpCancelReservedHandle(HANDLE_TABLE *table, HANDLE handle)
{
    uint64_t pf;
    uint32_t idx;

    if (!table || !table->entries || handle < 0 || (handle & 3))
        return;

    pf = local_irq_save();
    idx = (uint32_t)handle / 4;
    if (table->entries && idx < table->capacity &&
        !table->entries[idx].object &&
        (table->entries[idx].attributes & OBJ_SLOT_RESERVED)) {
        table->entries[idx].object         = NULL;
        table->entries[idx].granted_access = 0;
        table->entries[idx].attributes     = 0;
        if (table->count > 0)
            table->count--;
        if (table->count < table->handle_limit)
            table->quota_warned = 0;
    }
    local_irq_restore(pf);
}

/* --- ob_handle_table_inherit --------------------------------------------- */

/* Shared accounting + HANDLE INHERIT trace for both best-effort and strict
 * handle-table inheritance (mirrors ObpAllocateHandle so every later
 * HANDLE FREE has a matching create-side trace and balanced type counts). */
static void handle_table_record_inherited(uint32_t idx, void *obj,
                                          OBJECT_HEADER *hdr)
{
    OBJECT_TYPE *mtype;

    hdr->handle_count++;
    mtype = ob_type_stats_slot(hdr->type);
    if (mtype) {
        int32_t cur = atomic_add_fetch_relaxed(&mtype->total_handles, 1);
        ob_stat_lift_peak(&mtype->peak_handles, cur);
    }
    if (g_ob_handle_trace) {
        klog(LOG_DEBUG, "ob", "HANDLE INHERIT H=0x%x obj=%p type=%s",
             ((uint64_t)idx * 4), obj,
             hdr->type && hdr->type->name ? hdr->type->name : "?");
    }
}

int ob_handle_table_inherit(HANDLE_TABLE *parent, HANDLE_TABLE *child)
{
    uint32_t i, count = 0, max_inherit_idx = 0;
    int any_inheritable = 0;
    OBJECT_HEADER *hdr;

    if (!parent || !child || !parent->entries || !child->entries)
        return -1;

    /* Find the highest parent slot that actually carries an inheritable handle.
     * Only that index has to fit in the child -- growing to the full parent
     * capacity (which may have expanded for NON-inheritable handles) would turn
     * a fits-fine inheritance into a false OOM. */
    for (i = 0; i < parent->capacity; i++) {
        if (parent->entries[i].object
            && (parent->entries[i].attributes & OBJ_INHERIT)) {
            max_inherit_idx = i;
            any_inheritable = 1;
        }
    }
    if (!any_inheritable)
        return 0;  /* nothing to inherit -- success, no growth needed */

    /* Grow the child toward covering the highest inheritable index. Best-effort
     * under memory pressure: if a grow fails, inherit what already fits and warn
     * rather than failing process creation. Failing here would be worse -- the
     * child task is already created and there is no teardown path yet, so a
     * failed CreateProcess would LEAK the task (a partially-inherited process
     * instead runs and frees its task normally on exit). Atomic all-or-fail with
     * proper child teardown is tracked as a Handle-Inheritance follow-up item. */
    while (child->capacity <= max_inherit_idx) {
        if (handle_table_grow(child) < 0)
            break;
    }

    for (i = 0; i <= max_inherit_idx && i < child->capacity; i++) {
        /* Snapshot the parent slot's object ONCE: the broader close-vs-inherit
         * race (no table lock yet) is owned by the handle-table locking
         * follow-up, but the copy, reference, stats, and INHERIT trace below
         * must all act on the SAME body, or the trace could log a different (or
         * NULL) object than the child actually inherited. */
        void *obj = parent->entries[i].object;
        if (!obj)
            continue;
        if (!(parent->entries[i].attributes & OBJ_INHERIT))
            continue;

        /* Copy entry at the same slot index (preserves HANDLE value) */
        child->entries[i].object         = obj;
        child->entries[i].granted_access = parent->entries[i].granted_access;
        child->entries[i].attributes     = parent->entries[i].attributes;
        child->count++;

        /* Child holds its own reference */
        ObReferenceObject(obj);
        hdr = OB_HEADER_FROM_BODY(obj);
        handle_table_record_inherited(i, obj, hdr);

        count++;
    }

    /* If the child could not be grown to cover the highest inheritable slot,
     * some inheritable handles were dropped -- surface it instead of silently
     * shipping a process missing handles it was supposed to inherit. */
    if (child->capacity <= max_inherit_idx)
        klog(LOG_WARN, "ob",
             "handle inheritance incomplete: child table OOM (got %u handles)",
             (uint64_t)count);

    return (int)count;
}

/* Strict all-or-fail handle inheritance for private NT process construction:
 * pins each parent object via ObReferenceObjectSafe under local_irq_save BEFORE
 * growing or installing into child, commits accounting + HANDLE INHERIT trace
 * + entry install indivisibly, and unwinds every copied reference on OOM. */
int ob_handle_table_inherit_strict(HANDLE_TABLE *parent, HANDLE_TABLE *child)
{
    uint32_t i, cap;
    uint32_t count = 0;

    if (!parent || !child || !parent->entries || !child->entries)
        return -1;

    cap = parent->capacity;
    for (i = 1; i < cap; i++) {
        void *obj = (void *)0;
        uint32_t access = 0, attrs = 0;
        OBJECT_HEADER *hdr;
        uint64_t pf;

        pf = local_irq_save();
        if (!parent->entries || i >= parent->capacity) {
            local_irq_restore(pf);
            break;
        }
        obj = parent->entries[i].object;
        attrs = parent->entries[i].attributes;
        access = parent->entries[i].granted_access;
        if (!obj || !(attrs & OBJ_INHERIT) || ObReferenceObjectSafe(obj) != 0) {
            local_irq_restore(pf);
            continue;
        }

        /* Keep local IRQs masked across grow + accounting + publish so the
         * pinned object reference is never orphaned outside child->entries. */
        while (child->capacity <= i) {
            if (handle_table_grow(child) < 0) {
                ObDereferenceObject(obj);
                local_irq_restore(pf);
                ob_handle_table_destroy(child);
                return -1;
            }
        }

        hdr = OB_HEADER_FROM_BODY(obj);
        handle_table_record_inherited(i, obj, hdr);
        child->entries[i].object         = obj;
        child->entries[i].granted_access = access;
        child->entries[i].attributes     = attrs;
        child->count++;
        local_irq_restore(pf);
        count++;
    }

    return (int)count;
}

/* --- ob_handle_table_set_limit (S14) ------------------------------------- */

void ob_handle_table_set_limit(HANDLE_TABLE *table, uint32_t new_limit)
{
    if (!table)
        return;
    if (new_limit > HANDLE_TABLE_ABSOLUTE_MAX)
        new_limit = HANDLE_TABLE_ABSOLUTE_MAX;
    table->handle_limit = new_limit;
    /* A limit change starts a fresh quota policy: re-arm the one-shot warning so
     * the first exhaustion under the NEW limit is reported (otherwise raising the
     * limit after an episode would suppress the next real exhaustion). */
    table->quota_warned = 0;
}
