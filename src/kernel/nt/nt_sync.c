/* ============================================================================
 * nt_sync.c -- NT synchronization object SSDT handlers
 *
 * Event, mutex (mutant), semaphore SSDT wrappers routing through the
 * Object Manager sync types (event, mutex, semaphore).  Also provides
 * NtWaitForSingleObject (upgraded), NtWaitForMultipleObjects, and
 * NtSignalAndWaitForSingleObject.  Keyed events are registered as stubs;
 * the real implementation is owned by the futex/keyed-event work in
 * 03-memory-concurrency/TODO-08 (advanced sync).
 * ============================================================================ */

#include "kernel/nt/nt_sync.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/zw.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/sched/ktimer.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/semaphore.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_ns.h"
#include "kernel/ob/ob_event.h"
#include "kernel/ob/ob_timer.h"
#include "kernel/ob/ob_mutex.h"
#include "kernel/ob/ob_semaphore.h"
#include "kernel/ob/ob_process.h"
#include "kernel/ipc/alpc_port.h" /* ObpAlpcPortType + ALPC_PORT for waitable ports */
#include "kernel/klog.h"
#include "kernel/timer.h"
#include "kernel/nt/filetime.h"
#include "kernel/time/wall_clock.h"

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

/* ---- Helper: extract path from OBJECT_ATTRIBUTES ----------------------- */
static const char *sync_oa_name(OBJECT_ATTRIBUTES *oa)
{
    if (!oa || !oa->ObjectName || !oa->ObjectName->Buffer)
        return (const char *)0;
    return (const char *)oa->ObjectName->Buffer;
}

/* ---- Helper: resolve an open name for the object-manager lookup ----------
 * Create takes a bare leaf and files it under \BaseNamedObjects, so open has to
 * accept that same leaf. A name holding any separator is already a path, with
 * or without its leading backslash, and goes to the resolver unchanged: only
 * the resolver knows what it means. PURE. Returns the name to look up, or NULL
 * when a leaf does not fit `buf`: a cut name could find another object.
 * ----------------------------------------------------------------------- */
const char *nt_sync_open_name(const char *name, char *buf, size_t cap)
{
    const char *p;
    int n;

    for (p = name; *p; p++) {
        if (*p == '\\')
            return name;
    }
    n = snprintf(buf, cap, "\\BaseNamedObjects\\%s", name);
    return (n >= 0 && (size_t)n < cap) ? buf : (const char *)0;
}

/* ---- Helper: look up sync object by handle and verify type -------------- */
static void *sync_lookup(HANDLE handle, const OBJECT_TYPE *expected)
{
    HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(
        &task_current()->handle_table, handle);
    OBJECT_HEADER *hdr;

    if (!entry || !entry->object)
        return (void *)0;

    hdr = OB_HEADER_FROM_BODY(entry->object);
    if (hdr->type != expected)
        return (void *)0;

    return entry->object;
}

/* ---- Helper: mutant ownership + hold depth ------------------------------
 * NT mutants are recursively acquirable by their owner.  `recursion` counts
 * acquisitions beyond the first and is mutated only by the owning thread.
 * Hold depth = 0 when free, 1 + recursion when owned.  The NT mutant count
 * is 1 - depth (1 = signalled/free, 0 = owned once, negative = recursive).
 * ----------------------------------------------------------------------- */
/* Recursion ceiling: hold depth 1 + recursion must stay representable as
 * the NT mutant count (1 - depth) in int32, and an unbounded counter
 * would wrap to an early unlock after 2^32 owner re-acquisitions. */
#define MUTANT_MAX_RECURSION  ((uint32_t)0x7FFFFFFE)

static int mutant_owned_by_current(MUTEX_OBJECT *mo)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();

    return mutex_is_locked(&mo->mutex) &&
           mo->mutex.owner_task == cur->pid &&
           (!thr || mo->mutex.owner_thread == thr->id);
}

static int32_t mutant_count(MUTEX_OBJECT *mo)
{
    if (!mutex_is_locked(&mo->mutex))
        return 1;
    return -(int32_t)mo->recursion;  /* 1 - (1 + recursion) */
}

/* ======================================================================== */
/* EVENT handlers (SSDT 0x0070-0x0075)                                     */
/* ======================================================================== */

/* ---- NtCreateEvent (0x0070) ---------------------------------------------
 * a1 = HANDLE* out, a2 = ACCESS_MASK, a3 = OBJECT_ATTRIBUTES*,
 * a4 = EventType, a5 = InitialState.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtCreateEvent_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                      uint64_t a4, uint64_t a5)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    event_type_t type = (a4 == SynchronizationEvent)
                        ? EVENT_AUTO_RESET : EVENT_MANUAL_RESET;
    int initial = (int)a5;
    const char *name;
    HANDLE h;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    h = NtCreateEvent(&task_current()->handle_table, name, type, initial);
    if (h == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;

    *out = h;
    return STATUS_SUCCESS;
}

/* ---- NtOpenEvent (0x0071) -----------------------------------------------
 * a1 = HANDLE* out, a2 = ACCESS_MASK, a3 = OBJECT_ATTRIBUTES*.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtOpenEvent_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    const char *name;
    char leaf_path[OB_PATH_MAX];
    void *body;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    if (!name)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    name = nt_sync_open_name(name, leaf_path, sizeof(leaf_path));
    if (!name || ObLookupObjectByName(name, ObpEventType, 0, &body) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    *out = ObpAllocateHandle(&task_current()->handle_table, body, 0, 0);
    ObDereferenceObject(body);
    if (*out == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;
    return STATUS_SUCCESS;
}

/* ---- Completion of a native I/O call ---------------------------------- */

NTSTATUS nt_io_completion_begin(uint64_t event_handle, uint64_t apc_routine,
                                NT_IO_COMPLETION *c)
{
    HANDLE_TABLE_ENTRY *entry;
    void *body;

    c->event = (void *)0;
    if (apc_routine)
        return STATUS_NOT_SUPPORTED;
    if (!event_handle)
        return STATUS_SUCCESS;

    /* Events carry no granted access yet (ObpAllocateHandle(.., 0, 0) in
     * ob_event.c), so the type is the whole check, as in NtSetEvent. The
     * slot's object is read once: the type check, the reference and the
     * event kept are of the same body, even if the slot is reused between
     * them. */
    entry = ObpLookupHandle(&task_current()->handle_table, (HANDLE)(int32_t)event_handle);
    body = entry ? __atomic_load_n(&entry->object, __ATOMIC_ACQUIRE) : (void *)0;
    if (!body)
        return STATUS_INVALID_HANDLE;
    if (OB_HEADER_FROM_BODY(body)->type != ObpEventType)
        return STATUS_OBJECT_TYPE_MISMATCH;
    if (ObReferenceObjectSafe(body) != 0)
        return STATUS_INVALID_HANDLE;

    c->event = body;
    event_reset(&((EVENT_OBJECT *)c->event)->event);
    return STATUS_SUCCESS;
}

void nt_io_completion_end(NT_IO_COMPLETION *c)
{
    if (!c->event)
        return;
    event_set(&((EVENT_OBJECT *)c->event)->event);
    ObDereferenceObject(c->event);
    c->event = (void *)0;
}

/* ---- NtSetEvent (0x0072) ------------------------------------------------
 * a1 = HANDLE, a2 = int32_t* PreviousState (out, may be NULL).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtSetEvent_handler(uint64_t a1, uint64_t a2)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int32_t *prev = (int32_t *)a2;
    EVENT_OBJECT *eo;

    eo = (EVENT_OBJECT *)sync_lookup(handle, ObpEventType);
    if (!eo)
        return STATUS_INVALID_HANDLE;

    if (prev)
        *prev = event_is_set(&eo->event);

    event_set(&eo->event);
    return STATUS_SUCCESS;
}

/* ---- NtResetEvent (0x0073) ---------------------------------------------- */
static NTSTATUS NtResetEvent_handler(uint64_t a1, uint64_t a2)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int32_t *prev = (int32_t *)a2;
    EVENT_OBJECT *eo;

    eo = (EVENT_OBJECT *)sync_lookup(handle, ObpEventType);
    if (!eo)
        return STATUS_INVALID_HANDLE;

    if (prev)
        *prev = event_is_set(&eo->event);

    event_reset(&eo->event);
    return STATUS_SUCCESS;
}

/* ---- NtPulseEvent (0x0074) ---------------------------------------------- */
static NTSTATUS NtPulseEvent_handler(uint64_t a1, uint64_t a2)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int32_t *prev = (int32_t *)a2;
    EVENT_OBJECT *eo;

    eo = (EVENT_OBJECT *)sync_lookup(handle, ObpEventType);
    if (!eo)
        return STATUS_INVALID_HANDLE;

    if (prev)
        *prev = event_is_set(&eo->event);

    /* Pulse: set then immediately reset -- wakes waiting threads */
    event_set(&eo->event);
    event_reset(&eo->event);
    return STATUS_SUCCESS;
}

/* ---- NtQueryEvent (0x0075) ---------------------------------------------- */
static NTSTATUS NtQueryEvent_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                     uint64_t a4)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    EVENT_BASIC_INFORMATION *info = (EVENT_BASIC_INFORMATION *)a3;
    uint32_t length = (uint32_t)a4;
    EVENT_OBJECT *eo;

    (void)a2;

    if (!info || length < sizeof(EVENT_BASIC_INFORMATION))
        return STATUS_BUFFER_TOO_SMALL;

    eo = (EVENT_OBJECT *)sync_lookup(handle, ObpEventType);
    if (!eo)
        return STATUS_INVALID_HANDLE;

    info->EventType = (eo->event.type == EVENT_AUTO_RESET)
                      ? SynchronizationEvent : NotificationEvent;
    info->EventState = (uint32_t)event_is_set(&eo->event);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* MUTANT handlers (SSDT 0x0076-0x0079)                                    */
/* ======================================================================== */

/* ---- NtCreateMutant (0x0076) --------------------------------------------
 * a1 = HANDLE* out, a2 = ACCESS_MASK, a3 = OBJECT_ATTRIBUTES*,
 * a4 = InitialOwner (bool).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtCreateMutant_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                       uint64_t a4)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    int initial_owner = (int)a4;
    const char *name;
    HANDLE h;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    h = NtCreateMutex(&task_current()->handle_table, name, initial_owner);
    if (h == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;

    *out = h;
    return STATUS_SUCCESS;
}

/* ---- NtOpenMutant (0x0077) ---------------------------------------------- */
static NTSTATUS NtOpenMutant_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    const char *name;
    char leaf_path[OB_PATH_MAX];
    void *body;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    if (!name)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    name = nt_sync_open_name(name, leaf_path, sizeof(leaf_path));
    if (!name || ObLookupObjectByName(name, ObpMutexType, 0, &body) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    *out = ObpAllocateHandle(&task_current()->handle_table, body, 0, 0);
    ObDereferenceObject(body);
    if (*out == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;
    return STATUS_SUCCESS;
}

/* ---- NtReleaseMutant (0x0078) -------------------------------------------
 * a1 = HANDLE, a2 = int32_t* PreviousCount (out, may be NULL).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtReleaseMutant_handler(uint64_t a1, uint64_t a2)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int32_t *prev = (int32_t *)a2;
    MUTEX_OBJECT *mo;

    mo = (MUTEX_OBJECT *)sync_lookup(handle, ObpMutexType);
    if (!mo)
        return STATUS_INVALID_HANDLE;

    if (!mutant_owned_by_current(mo))
        return STATUS_MUTANT_NOT_OWNED;

    if (prev)
        *prev = mutant_count(mo);

    /* Recursive acquisitions unwind before the mutex itself is released */
    if (mo->recursion > 0) {
        mo->recursion--;
        return STATUS_SUCCESS;
    }

    mutex_unlock(&mo->mutex);
    return STATUS_SUCCESS;
}

/* ---- NtQueryMutant (0x0079) --------------------------------------------- */
static NTSTATUS NtQueryMutant_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                      uint64_t a4)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    MUTANT_BASIC_INFORMATION *info = (MUTANT_BASIC_INFORMATION *)a3;
    uint32_t length = (uint32_t)a4;
    MUTEX_OBJECT *mo;

    (void)a2;

    if (!info || length < sizeof(MUTANT_BASIC_INFORMATION))
        return STATUS_BUFFER_TOO_SMALL;

    mo = (MUTEX_OBJECT *)sync_lookup(handle, ObpMutexType);
    if (!mo)
        return STATUS_INVALID_HANDLE;

    info->CurrentCount = mutant_count(mo);
    /* Thread-aware ownership, matching mutant_owned_by_current so query
     * agrees with the release/re-acquire ownership predicate. */
    info->OwnedByCaller = mutant_owned_by_current(mo) ? 1 : 0;
    info->AbandonedState = (uint8_t)(mo->abandoned ? 1 : 0);
    info->_pad[0] = 0;
    info->_pad[1] = 0;
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* SEMAPHORE handlers (SSDT 0x007A-0x007D)                                 */
/* ======================================================================== */

/* ---- NtCreateSemaphore (0x007A) -----------------------------------------
 * a1 = HANDLE* out, a2 = ACCESS_MASK, a3 = OBJECT_ATTRIBUTES*,
 * a4 = InitialCount, a5 = MaximumCount.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtCreateSemaphore_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                          uint64_t a4, uint64_t a5)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    int32_t initial = (int32_t)a4;
    int32_t maximum = (int32_t)a5;
    const char *name;
    HANDLE h;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;
    if (initial < 0 || maximum <= 0 || initial > maximum)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    h = NtCreateSemaphore(&task_current()->handle_table, name, initial, maximum);
    if (h == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;

    *out = h;
    return STATUS_SUCCESS;
}

/* ---- NtOpenSemaphore (0x007B) ------------------------------------------- */
static NTSTATUS NtOpenSemaphore_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    const char *name;
    char leaf_path[OB_PATH_MAX];
    void *body;

    (void)a2;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    name = sync_oa_name(oa);
    if (!name)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    name = nt_sync_open_name(name, leaf_path, sizeof(leaf_path));
    if (!name || ObLookupObjectByName(name, ObpSemaphoreType, 0, &body) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    *out = ObpAllocateHandle(&task_current()->handle_table, body, 0, 0);
    ObDereferenceObject(body);
    if (*out == INVALID_HANDLE_VALUE)
        return STATUS_NO_MEMORY;
    return STATUS_SUCCESS;
}

/* ---- Helper: checked semaphore release -----------------------------------
 * Shared by NtReleaseSemaphore and NtSignalAndWait so every release path
 * enforces MaximumCount.  Validates in 64-bit arithmetic (the int32 sum
 * `value + release_count` wraps near INT32_MAX and would bypass the cap);
 * no output is written until validation passes.
 * ----------------------------------------------------------------------- */
static NTSTATUS sem_release_checked(SEMAPHORE_OBJECT *so,
                                    int32_t release_count, int32_t *prev)
{
    int32_t cur = sem_value(&so->semaphore);

    if ((int64_t)cur + (int64_t)release_count > (int64_t)so->max_count)
        return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    if (prev)
        *prev = cur;

    /* Batched release: O(waiters), not O(release_count) -- a ring-3
     * caller can pass a ReleaseCount up to MaximumCount (INT32_MAX). */
    sem_signal_n(&so->semaphore, release_count);

    return STATUS_SUCCESS;
}

/* ---- NtReleaseSemaphore (0x007C) ----------------------------------------
 * a1 = HANDLE, a2 = ReleaseCount, a3 = int32_t* PreviousCount (out).
 * ----------------------------------------------------------------------- */
static NTSTATUS NtReleaseSemaphore_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    int32_t release_count = (int32_t)a2;
    int32_t *prev = (int32_t *)a3;
    SEMAPHORE_OBJECT *so;

    if (release_count <= 0)
        return STATUS_INVALID_PARAMETER;

    so = (SEMAPHORE_OBJECT *)sync_lookup(handle, ObpSemaphoreType);
    if (!so)
        return STATUS_INVALID_HANDLE;

    return sem_release_checked(so, release_count, prev);
}

/* ---- NtQuerySemaphore (0x007D) ------------------------------------------ */
static NTSTATUS NtQuerySemaphore_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                         uint64_t a4)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    SEMAPHORE_BASIC_INFORMATION *info = (SEMAPHORE_BASIC_INFORMATION *)a3;
    uint32_t length = (uint32_t)a4;
    SEMAPHORE_OBJECT *so;

    (void)a2;

    if (!info || length < sizeof(SEMAPHORE_BASIC_INFORMATION))
        return STATUS_BUFFER_TOO_SMALL;

    so = (SEMAPHORE_OBJECT *)sync_lookup(handle, ObpSemaphoreType);
    if (!so)
        return STATUS_INVALID_HANDLE;

    info->CurrentCount = sem_value(&so->semaphore);
    info->MaximumCount = so->max_count;
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* WAIT handlers (SSDT 0x0006-0x0008)                                      */
/* ======================================================================== */

/* ---- Wait plumbing -------------------------------------------------------
 * All waits resolve the handle ONCE, pin the object body with a reference
 * (so a concurrent NtClose cannot free it mid-wait), then operate on the
 * pinned body.  Multi-object WaitAll is all-or-none: objects are acquired
 * with non-blocking try-acquires and rolled back in reverse on any partial
 * failure, so a failed or timed-out WaitAll consumes nothing.
 * ----------------------------------------------------------------------- */

/* Event backing a body for the event-carried types (event/timer/ALPC) */
static event_t *wait_body_event(void *body, const OBJECT_TYPE *type)
{
    if (type == ObpEventType)
        return &((EVENT_OBJECT *)body)->event;
    if (type == ObpTimerType)
        return &((TIMER_OBJECT *)body)->event;
    return &((ALPC_PORT *)body)->SignalledEvent;
}

/* Is this body a type NtWaitXxx can wait on?  ALPC ports qualify only when
 * created with ALPC_PORTFLG_WAITABLE_PORT; non-waitable ports report
 * OBJECT_TYPE_MISMATCH so the caller learns the port is not
 * wait-compatible. */
static int wait_body_waitable(void *body, const OBJECT_TYPE *type)
{
    if (type == ObpAlpcPortType)
        return ((ALPC_PORT *)body)->IsWaitable;
    return type == ObpEventType || type == ObpMutexType ||
           type == ObpSemaphoreType || type == ObpProcessType ||
           type == ObpTimerType;
}

/* Non-blocking consuming acquire.  Returns 1 on success; *abandoned is set
 * (not cleared) when a mutant was abandoned by a dead owner.  Abandonment
 * is only CLEARED by wait_commit_abandoned() after the overall wait
 * succeeds, so a rolled-back WaitAll preserves the abandoned flag.
 * *limit (nullable) is set when an owned mutant is at MUTANT_MAX_RECURSION
 * so callers surface STATUS_MUTANT_LIMIT_EXCEEDED instead of TIMEOUT. */
static int wait_try_acquire(void *body, const OBJECT_TYPE *type,
                            int *abandoned, int *limit)
{
    if (type == ObpEventType || type == ObpTimerType ||
        type == ObpAlpcPortType)
        return event_try_consume(wait_body_event(body, type));

    if (type == ObpMutexType) {
        MUTEX_OBJECT *mo = (MUTEX_OBJECT *)body;
        if (mutant_owned_by_current(mo)) {
            if (mo->recursion >= MUTANT_MAX_RECURSION) {
                if (limit)
                    *limit = 1;  /* ceiling -- never wrap to unlock */
                return 0;
            }
            mo->recursion++;
            return 1;
        }
        if (!mutex_trylock(&mo->mutex))
            return 0;
        if (mo->abandoned && abandoned)
            *abandoned = 1;
        return 1;
    }

    if (type == ObpSemaphoreType)
        return sem_trywait(&((SEMAPHORE_OBJECT *)body)->semaphore);

    if (type == ObpProcessType) {
        struct task *t = ((PROCESS_OBJECT *)body)->task;
        return t && t->state == TASK_DEAD;  /* non-consuming */
    }

    return 0;
}

/* Non-consuming readiness peek used by the WaitAll prepass so a single
 * late-missing object does not churn acquire+rollback on every poll pass.
 * *limit (nullable) is set for an owned mutant at the recursion ceiling. */
static int wait_is_ready(void *body, const OBJECT_TYPE *type, int *limit)
{
    if (type == ObpEventType || type == ObpTimerType ||
        type == ObpAlpcPortType)
        return event_is_set(wait_body_event(body, type));

    if (type == ObpMutexType) {
        MUTEX_OBJECT *mo = (MUTEX_OBJECT *)body;
        if (mutant_owned_by_current(mo)) {
            if (mo->recursion >= MUTANT_MAX_RECURSION) {
                if (limit)
                    *limit = 1;
                return 0;
            }
            return 1;
        }
        return !mutex_is_locked(&mo->mutex);
    }

    if (type == ObpSemaphoreType)
        return sem_value(&((SEMAPHORE_OBJECT *)body)->semaphore) > 0;

    if (type == ObpProcessType) {
        struct task *t = ((PROCESS_OBJECT *)body)->task;
        return t && t->state == TASK_DEAD;
    }

    return 0;
}

/* Undo one wait_try_acquire() so a partially-satisfied WaitAll consumes
 * nothing.  Auto-reset events get their signal restored (event_set on a
 * manual-reset event that was only peeked is skipped -- it never cleared).
 * The spurious wake a restore can hand a third-party waiter is benign:
 * every waiter re-checks its condition. */
static void wait_rollback(void *body, const OBJECT_TYPE *type)
{
    if (type == ObpEventType || type == ObpTimerType ||
        type == ObpAlpcPortType) {
        event_t *ev = wait_body_event(body, type);
        if (ev->type == EVENT_AUTO_RESET)
            event_set(ev);
        return;
    }

    if (type == ObpMutexType) {
        MUTEX_OBJECT *mo = (MUTEX_OBJECT *)body;
        if (mo->recursion > 0)
            mo->recursion--;
        else
            mutex_unlock(&mo->mutex);
        return;
    }

    if (type == ObpSemaphoreType)
        sem_signal(&((SEMAPHORE_OBJECT *)body)->semaphore);

    /* process: try-acquire is non-consuming, nothing to undo */
}

/* NT clears mutant abandonment once a wait successfully acquires it */
static void wait_commit_abandoned(void *body, const OBJECT_TYPE *type)
{
    if (type == ObpMutexType)
        ((MUTEX_OBJECT *)body)->abandoned = 0;
}

/* Drop the Phase-A pins on the first n bodies */
static void wait_unpin(void **bodies, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        ObDereferenceObject(bodies[i]);
}

/* Static BSS pool for 1-tick blocking waits. Keeping KTIMER/KDPC/event_t in
 * static memory (never on the waiter's kernel stack) ensures that terminating
 * a blocked waiter can never leave a live timer pointing into a freed stack,
 * and avoids any KeFlushQueuedDpcs() global barrier or kfree() at DISPATCH. */
enum {
    NT_TICK_WAIT_SLOTS = 64,
    NT_TW_FREE         = 0,
    NT_TW_ARMED        = 1,
    NT_TW_FIRED        = 2,
    NT_TW_ABANDONED    = 3
};

struct nt_tick_wait_slot {
    volatile uint32_t state;
    uint32_t          owner_pid;
    uint32_t          owner_tid;
    event_t           ev;
    kernel_timer_t    tmr;
    KDPC              dpc;
};

static struct nt_tick_wait_slot s_tick_waits[NT_TICK_WAIT_SLOTS];

static void nt_wait_timer_dpc(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    struct nt_tick_wait_slot *slot = (struct nt_tick_wait_slot *)ctx;
    uint32_t expected = NT_TW_ARMED;
    (void)dpc;
    (void)arg1;
    (void)arg2;
    if (!slot)
        return;
    event_set(&slot->ev);
    if (__atomic_compare_exchange_n(&slot->state, &expected, NT_TW_FIRED, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    /* Waiter already abandoned this slot; release it back to FREE now that
     * the DPC is done touching the slot. */
    if (expected == NT_TW_ABANDONED)
        __atomic_store_n(&slot->state, NT_TW_FREE, __ATOMIC_RELEASE);
}

static struct nt_tick_wait_slot *nt_tick_wait_alloc(uint32_t pid, uint32_t tid)
{
    uint32_t i;
    for (i = 0; i < NT_TICK_WAIT_SLOTS; i++) {
        uint32_t expected = NT_TW_FREE;
        if (__atomic_compare_exchange_n(&s_tick_waits[i].state, &expected,
                                        NT_TW_ARMED, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            s_tick_waits[i].owner_pid = pid;
            s_tick_waits[i].owner_tid = tid;
            return &s_tick_waits[i];
        }
        /* Reclaim a FIRED slot whose waiter was terminated before returning. */
        if (expected == NT_TW_FIRED) {
            struct task *ot = task_get_by_pid(s_tick_waits[i].owner_pid);
            uint32_t otid = s_tick_waits[i].owner_tid;
            int dead = (!ot || ot->state == TASK_DEAD || otid >= ot->num_threads ||
                        ot->threads[otid].state == THREAD_DEAD ||
                        ot->threads[otid].state == THREAD_FREE);
            if (dead &&
                __atomic_compare_exchange_n(&s_tick_waits[i].state, &expected,
                                            NT_TW_ARMED, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                s_tick_waits[i].owner_pid = pid;
                s_tick_waits[i].owner_tid = tid;
                return &s_tick_waits[i];
            }
        }
    }
    return (struct nt_tick_wait_slot *)0;
}

static void nt_wait_block_one_tick(void)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    struct nt_tick_wait_slot *slot =
        nt_tick_wait_alloc(cur ? cur->pid : 0u, thr ? thr->id : 0u);

    if (!slot) {
        yield();
        return;
    }

    event_init(&slot->ev, "wait_tick", EVENT_AUTO_RESET, 0);
    KeInitializeTimer(&slot->tmr);
    KeInitializeDpc(&slot->dpc, nt_wait_timer_dpc, slot);
    KeSetTimer(&slot->tmr, system_get_ticks() + 1ULL, &slot->dpc);
    event_wait(&slot->ev);

    if (KeCancelTimer(&slot->tmr)) {
        /* Cancelled before DPC was queued; safe to release immediately. */
        __atomic_store_n(&slot->state, NT_TW_FREE, __ATOMIC_RELEASE);
    } else {
        uint32_t expected = NT_TW_FIRED;
        if (__atomic_compare_exchange_n(&slot->state, &expected, NT_TW_FREE, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
        /* DPC is still in flight; hand ownership to DPC so it releases to FREE. */
        expected = NT_TW_ARMED;
        if (!__atomic_compare_exchange_n(&slot->state, &expected, NT_TW_ABANDONED,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (expected == NT_TW_FIRED)
                __atomic_store_n(&slot->state, NT_TW_FREE, __ATOMIC_RELEASE);
        }
    }
}

/* ---- Blocking single-object wait on a pinned body ----------------------- */
static NTSTATUS wait_on_body(void *body, const OBJECT_TYPE *type,
                             uint32_t timeout_ms)
{
    int abandoned = 0;
    int limit = 0;

    /* Poll: exactly one consuming try-acquire, never blocks */
    if (timeout_ms == 0) {
        if (!wait_try_acquire(body, type, &abandoned, &limit))
            return limit ? STATUS_MUTANT_LIMIT_EXCEEDED : STATUS_TIMEOUT;
        wait_commit_abandoned(body, type);
        return abandoned ? STATUS_ABANDONED : STATUS_SUCCESS;
    }

    if (type == ObpEventType || type == ObpTimerType ||
        type == ObpAlpcPortType) {
        event_t *ev = wait_body_event(body, type);
        if (timeout_ms == 0xFFFFFFFF) {
            event_wait(ev);
            return STATUS_SUCCESS;
        }
        {
            uint64_t deadline;
            if (event_try_consume(ev))
                return STATUS_SUCCESS;
            deadline = uptime_ns() + (uint64_t)timeout_ms * 1000000ULL;
            for (;;) {
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                nt_wait_block_one_tick();
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                if (event_try_consume(ev))
                    return STATUS_SUCCESS;
            }
        }
    }

    if (type == ObpMutexType) {
        MUTEX_OBJECT *mo = (MUTEX_OBJECT *)body;
        if (mutant_owned_by_current(mo)) {
            if (mo->recursion >= MUTANT_MAX_RECURSION)
                return STATUS_MUTANT_LIMIT_EXCEEDED;
            mo->recursion++;
            return STATUS_SUCCESS;
        }
        if (timeout_ms == 0xFFFFFFFF) {
            mutex_lock(&mo->mutex);
        } else if (!mutex_trylock(&mo->mutex)) {
            uint64_t deadline = uptime_ns()
                                + (uint64_t)timeout_ms * 1000000ULL;
            for (;;) {
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                nt_wait_block_one_tick();
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                if (mutex_trylock(&mo->mutex))
                    break;
            }
        }
        if (mo->abandoned) {
            mo->abandoned = 0;
            return STATUS_ABANDONED;
        }
        return STATUS_SUCCESS;
    }

    if (type == ObpSemaphoreType) {
        semaphore_t *s = &((SEMAPHORE_OBJECT *)body)->semaphore;
        if (timeout_ms == 0xFFFFFFFF) {
            sem_wait(s);
            return STATUS_SUCCESS;
        }
        if (!sem_trywait(s)) {
            uint64_t deadline = uptime_ns()
                                + (uint64_t)timeout_ms * 1000000ULL;
            for (;;) {
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                nt_wait_block_one_tick();
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                if (sem_trywait(s))
                    break;
            }
        }
        return STATUS_SUCCESS;
    }

    if (type == ObpProcessType) {
        /* Wait for process termination.  task_waitpid() blocks until the
         * child dies and reaps it; it returns immediately when the task
         * is already TASK_DEAD. */
        struct task *t = ((PROCESS_OBJECT *)body)->task;
        if (!t)
            return STATUS_INVALID_HANDLE;
        if (timeout_ms != 0xFFFFFFFF && t->state != TASK_DEAD) {
            uint64_t deadline = uptime_ns()
                                + (uint64_t)timeout_ms * 1000000ULL;
            for (;;) {
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                nt_wait_block_one_tick();
                if (uptime_ns() >= deadline)
                    return STATUS_TIMEOUT;
                if (t->state == TASK_DEAD)
                    break;
            }
        }
        task_waitpid(t->pid);
        return STATUS_SUCCESS;
    }

    return STATUS_OBJECT_TYPE_MISMATCH;
}

/* ---- Helper: wait on a single sync object by handle --------------------- */
static NTSTATUS wait_on_handle(HANDLE handle, uint32_t timeout_ms)
{
    HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(
        &task_current()->handle_table, handle);
    OBJECT_HEADER *hdr;
    void *body;
    NTSTATUS status;

    if (!entry || !entry->object)
        return STATUS_INVALID_HANDLE;

    body = entry->object;
    hdr = OB_HEADER_FROM_BODY(body);

    if (!wait_body_waitable(body, hdr->type))
        return STATUS_OBJECT_TYPE_MISMATCH;
    if (hdr->type == ObpProcessType && !((PROCESS_OBJECT *)body)->task)
        return STATUS_INVALID_HANDLE;

    /* Pin the body so a concurrent NtClose cannot free it mid-wait
     * (ObReferenceObjectSafe returns 0 on success, -1 if the object is
     * already dying) */
    if (ObReferenceObjectSafe(body) != 0)
        return STATUS_INVALID_HANDLE;

    status = wait_on_body(body, hdr->type, timeout_ms);

    ObDereferenceObject(body);
    return status;
}

/* ---- Helper: convert NT timeout (100-ns) to ms --------------------------
 * NULL = infinite (0xFFFFFFFF sentinel), 0 = poll, negative = relative
 * interval, positive = absolute FILETIME deadline.  Conversion runs
 * through ke_delay_interval_to_ms (INT64_MIN-safe magnitude; an expired
 * absolute deadline resolves to a poll).  Without a wall-clock source an
 * absolute deadline is treated as expired rather than hanging forever,
 * and a huge finite interval clamps BELOW the infinite sentinel. */
static NTSTATUS nt_timeout_to_ms(uint64_t timeout_ptr, uint32_t *out_ms)
{
    int64_t t;
    FILETIME now = 0;
    uint32_t ms;
    NTSTATUS st;

    *out_ms = 0xFFFFFFFF;       /* infinite */
    if (!timeout_ptr)
        return STATUS_SUCCESS;
    st = nt_get(&t, (const void *)timeout_ptr, sizeof(t));
    if (!NT_SUCCESS(st))
        return st;
    *out_ms = 0;                /* poll */
    if (t == 0)
        return STATUS_SUCCESS;
    if (t > 0) {
        /* Sourced, not merely initialized: an unsourced clock returns
         * placeholder-plus-monotonic time and a future deadline would
         * clamp to a ~49-day wait instead of polling. */
        if (!wall_clock_time_sourced())
            return STATUS_SUCCESS;
        now = KeQuerySystemTime();
        if (now == FILETIME_NOW_PLACEHOLDER)
            return STATUS_SUCCESS;
    }
    ms = ke_delay_interval_to_ms(t, now);
    *out_ms = ms == 0xFFFFFFFF ? 0xFFFFFFFE : ms;
    return STATUS_SUCCESS;
}

/* ---- NtWaitForSingleObject (0x0006) -- upgraded -------------------------
 * a1 = HANDLE, a2 = Alertable (bool), a3 = int64_t* Timeout.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtWaitForSingleObject_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE handle = (HANDLE)(int32_t)a1;
    uint32_t timeout_ms;

    (void)a2;

    NTSTATUS st = nt_timeout_to_ms(a3, &timeout_ms);
    if (!NT_SUCCESS(st))
        return st;
    return wait_on_handle(handle, timeout_ms);
}

/* ---- NtWaitForMultipleObjects (0x0007) ----------------------------------
 * a1 = Count, a2 = HANDLE* array, a3 = WaitType (WaitAll/WaitAny),
 * a4 = Alertable (bool), a5 = int64_t* Timeout.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtWaitForMultipleObjects_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                 uint64_t a4, uint64_t a5)
{
    uint32_t count = (uint32_t)a1;
    HANDLE *handles = (HANDLE *)a2;
    uint32_t wait_type = (uint32_t)a3;
    void *bodies[MAXIMUM_WAIT_OBJECTS];
    const OBJECT_TYPE *types[MAXIMUM_WAIT_OBJECTS];
    uint32_t timeout_ms;
    uint64_t deadline = 0;
    uint32_t i;

    (void)a4;

    if (!handles || count == 0 || count > MAXIMUM_WAIT_OBJECTS)
        return STATUS_INVALID_PARAMETER;
    if (wait_type != WaitAll && wait_type != WaitAny)
        return STATUS_INVALID_PARAMETER;

    NTSTATUS st = nt_timeout_to_ms(a5, &timeout_ms);
    if (!NT_SUCCESS(st))
        return st;

    /* Phase A: resolve every handle once, verify it is waitable, and pin
     * the body.  WaitAll additionally rejects duplicate objects (two
     * handles to the same object cannot both be acquired all-or-none). */
    for (i = 0; i < count; i++) {
        HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(
            &task_current()->handle_table, handles[i]);
        OBJECT_HEADER *hdr;
        NTSTATUS fail = 0;

        if (!entry || !entry->object) {
            fail = STATUS_INVALID_HANDLE;
        } else {
            hdr = OB_HEADER_FROM_BODY(entry->object);
            if (!wait_body_waitable(entry->object, hdr->type)) {
                fail = STATUS_OBJECT_TYPE_MISMATCH;
            } else if (hdr->type == ObpProcessType &&
                       !((PROCESS_OBJECT *)entry->object)->task) {
                fail = STATUS_INVALID_HANDLE;
            } else if (wait_type == WaitAll) {
                uint32_t j;
                for (j = 0; j < i; j++) {
                    if (bodies[j] == entry->object) {
                        fail = STATUS_INVALID_PARAMETER;
                        break;
                    }
                }
            }
        }
        if (!fail && ObReferenceObjectSafe(entry->object) != 0)
            fail = STATUS_INVALID_HANDLE;
        if (fail) {
            wait_unpin(bodies, i);
            return fail;
        }
        bodies[i] = entry->object;
        types[i] = OB_HEADER_FROM_BODY(entry->object)->type;
    }

    if (timeout_ms != 0 && timeout_ms != 0xFFFFFFFF)
        deadline = uptime_ns() + (uint64_t)timeout_ms * 1000000ULL;

    /* Phase B: poll-acquire loop on the pinned bodies */
    for (;;) {
        int limit_hit = 0;  /* an owned mutant is at the recursion ceiling */

        if (wait_type == WaitAny) {
            for (i = 0; i < count; i++) {
                int abandoned = 0;
                if (wait_try_acquire(bodies[i], types[i], &abandoned,
                                     &limit_hit)) {
                    wait_commit_abandoned(bodies[i], types[i]);
                    wait_unpin(bodies, count);
                    return abandoned
                           ? (NTSTATUS)(STATUS_ABANDONED + i)
                           : (NTSTATUS)(STATUS_WAIT_0 + i);
                }
            }
            /* A capped-owned mutant can never be acquired -- surface the
             * defined limit status immediately rather than spinning to the
             * deadline (or forever on an infinite timeout). */
            if (limit_hit) {
                wait_unpin(bodies, count);
                return STATUS_MUTANT_LIMIT_EXCEEDED;
            }
        } else {
            /* WaitAll: non-consuming readiness prepass first so a single
             * late-missing object does not churn acquire+rollback (and
             * spurious event_set rollback wakes) on every pass.  Scan ALL
             * objects (do not break early) so a capped-owned mutant is
             * detected regardless of its position -- such a mutant makes
             * the WaitAll permanently impossible, so it must surface the
             * limit status rather than hang behind an earlier not-ready
             * object. */
            int all_ready = 1;
            for (i = 0; i < count; i++) {
                if (!wait_is_ready(bodies[i], types[i], &limit_hit))
                    all_ready = 0;
            }
            if (limit_hit) {
                wait_unpin(bodies, count);
                return STATUS_MUTANT_LIMIT_EXCEEDED;
            }
            if (all_ready) {
                /* Acquire everything or roll back everything (a race can
                 * still steal an object between prepass and acquire). */
                int abandoned = 0;
                int32_t first_abandoned = -1;
                uint32_t got = 0;

                for (i = 0; i < count; i++) {
                    int this_abandoned = 0;
                    if (!wait_try_acquire(bodies[i], types[i],
                                          &this_abandoned, &limit_hit))
                        break;
                    if (this_abandoned && first_abandoned < 0) {
                        abandoned = 1;
                        first_abandoned = (int32_t)i;
                    }
                    got++;
                }
                if (got == count) {
                    for (i = 0; i < count; i++)
                        wait_commit_abandoned(bodies[i], types[i]);
                    wait_unpin(bodies, count);
                    return abandoned
                           ? (NTSTATUS)(STATUS_ABANDONED +
                                        (uint32_t)first_abandoned)
                           : STATUS_SUCCESS;
                }
                while (got > 0) {
                    got--;
                    wait_rollback(bodies[got], types[got]);
                }
            }
        }

        if (timeout_ms == 0 ||
            (timeout_ms != 0xFFFFFFFF && uptime_ns() >= deadline)) {
            wait_unpin(bodies, count);
            /* A capped-owned mutant that blocked satisfaction surfaces the
             * defined limit status rather than a bare timeout. */
            return limit_hit ? STATUS_MUTANT_LIMIT_EXCEEDED : STATUS_TIMEOUT;
        }
        nt_wait_block_one_tick();
    }
}

/* ---- NtSignalAndWaitForSingleObject (0x0008) ----------------------------
 * a1 = HANDLE ObjectToSignal, a2 = HANDLE WaitObject,
 * a3 = Alertable (bool), a4 = int64_t* Timeout.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtSignalAndWait_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                        uint64_t a4)
{
    HANDLE signal_h = (HANDLE)(int32_t)a1;
    HANDLE wait_h = (HANDLE)(int32_t)a2;
    uint32_t timeout_ms;
    HANDLE_TABLE_ENTRY *sig_entry, *wait_entry;
    OBJECT_HEADER *sig_hdr;
    const OBJECT_TYPE *wait_type;
    void *wait_body;
    NTSTATUS status;

    (void)a3;

    NTSTATUS st = nt_timeout_to_ms(a4, &timeout_ms);
    if (!NT_SUCCESS(st))
        return st;

    /* Resolve, validate, and pin the WAIT object BEFORE mutating the
     * signal object, so a failed call has no visible side effects. */
    wait_entry = ObpLookupHandle(&task_current()->handle_table, wait_h);
    if (!wait_entry || !wait_entry->object)
        return STATUS_INVALID_HANDLE;
    wait_body = wait_entry->object;
    wait_type = OB_HEADER_FROM_BODY(wait_body)->type;
    if (!wait_body_waitable(wait_body, wait_type))
        return STATUS_OBJECT_TYPE_MISMATCH;
    if (wait_type == ObpProcessType && !((PROCESS_OBJECT *)wait_body)->task)
        return STATUS_INVALID_HANDLE;
    if (ObReferenceObjectSafe(wait_body) != 0)
        return STATUS_INVALID_HANDLE;

    /* Signal the first object */
    sig_entry = ObpLookupHandle(&task_current()->handle_table, signal_h);
    if (!sig_entry || !sig_entry->object) {
        ObDereferenceObject(wait_body);
        return STATUS_INVALID_HANDLE;
    }

    sig_hdr = OB_HEADER_FROM_BODY(sig_entry->object);

    if (sig_hdr->type == ObpEventType) {
        event_set(&((EVENT_OBJECT *)sig_entry->object)->event);
    } else if (sig_hdr->type == ObpMutexType) {
        /* Releasing a mutant requires ownership, same as NtReleaseMutant */
        MUTEX_OBJECT *mo = (MUTEX_OBJECT *)sig_entry->object;
        if (!mutant_owned_by_current(mo)) {
            ObDereferenceObject(wait_body);
            return STATUS_MUTANT_NOT_OWNED;
        }
        if (mo->recursion > 0)
            mo->recursion--;
        else
            mutex_unlock(&mo->mutex);
    } else if (sig_hdr->type == ObpSemaphoreType) {
        /* Same MaximumCount enforcement as NtReleaseSemaphore */
        status = sem_release_checked(
            (SEMAPHORE_OBJECT *)sig_entry->object, 1, (int32_t *)0);
        if (!NT_SUCCESS(status)) {
            ObDereferenceObject(wait_body);
            return status;
        }
    } else {
        ObDereferenceObject(wait_body);
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    /* Then wait on the second (pinned) object */
    status = wait_on_body(wait_body, wait_type, timeout_ms);
    ObDereferenceObject(wait_body);
    return status;
}

/* ======================================================================== */
/* KEYED EVENT stubs (SSDT 0x0084-0x0087) -- real implementation owned by  */
/* the futex/keyed-event work in 03-memory-concurrency/TODO-08            */
/* ======================================================================== */

static NTSTATUS NtKeyedEvent_stub(void)
{
    return STATUS_NOT_IMPLEMENTED;
}

/* ======================================================================== */
/* Registration                                                             */
/* ======================================================================== */

void nt_sync_register_ssdt(void)
{
    /* Event (0x0070-0x0075) */
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateEvent, NtCreateEvent_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenEvent, NtOpenEvent_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetEvent, NtSetEvent_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtResetEvent, NtResetEvent_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtPulseEvent, NtPulseEvent_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryEvent, NtQueryEvent_handler));

    /* Mutant (0x0076-0x0079) */
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateMutant, NtCreateMutant_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenMutant, NtOpenMutant_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtReleaseMutant, NtReleaseMutant_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryMutant, NtQueryMutant_handler));

    /* Semaphore (0x007A-0x007D) */
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateSemaphore, NtCreateSemaphore_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenSemaphore, NtOpenSemaphore_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtReleaseSemaphore, NtReleaseSemaphore_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQuerySemaphore, NtQuerySemaphore_handler));

    /* Wait (0x0006-0x0008) -- override NtWaitForSingleObject */
    ssdt_register(SSDT_ENTRY(SSDT_NtWaitForSingleObject, NtWaitForSingleObject_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtWaitForMultipleObjects, NtWaitForMultipleObjects_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSignalAndWaitForSingleObject, NtSignalAndWait_handler));

    /* Keyed events (0x0084-0x0087) -- stubs; owned by 03-memory-concurrency/TODO-08 */
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtCreateKeyedEvent, NtKeyedEvent_stub));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtOpenKeyedEvent, NtKeyedEvent_stub));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtWaitForKeyedEvent, NtKeyedEvent_stub));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtReleaseKeyedEvent, NtKeyedEvent_stub));

    klog(LOG_INFO, "nt", "NT sync: 21 handlers registered (SSDT 0x0070-0x0087 + 0x0006-0x0008)");
}
