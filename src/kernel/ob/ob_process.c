/* ============================================================================
 * ob_process.c -- Process object type: callbacks, namespace integration
 *
 * ObpProcessType wrapping task_t.
 * Each process is inserted into \KernelObjects\Process<PID>.
 * ============================================================================ */

#include "kernel/ob/ob_process.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_ns.h"
#include "kernel/sched/task.h"
#include "kernel/sched/spinlock.h"
#include "kernel/klog.h"

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

/* Serializes canonical task->ob_process_obj installation, lookup, and
 * teardown so two opens of a live PID can never produce distinct wrappers. */
static spinlock_t g_ob_process_lock = SPINLOCK_INIT;

/* --- Callbacks ----------------------------------------------------------- */

/*
 * process_on_delete -- called when ref_count hits 0 after ObMakeTemporaryObject.
 * NEVER invokes task_cleanup synchronously: resource reclamation runs off-CPU
 * in a safe reaper context (kworker for NT processes, launcher/waitpid barrier
 * for POSIX/test children) so remote termination cannot be interrupted by a
 * victim's KILL_ON_JOB_CLOSE handle and usermode isolation evidence stays intact.
 */
static void process_on_delete(void *body)
{
    PROCESS_OBJECT *po = (PROCESS_OBJECT *)body;
    uint64_t rflags;

    spin_lock_irqsave(&g_ob_process_lock, &rflags);
    if (po->task && po->task->ob_process_obj == body)
        po->task->ob_process_obj = NULL;
    po->task = NULL;
    spin_unlock_irqrestore(&g_ob_process_lock, rflags);
}

/* --- Type registration --------------------------------------------------- */

void ob_process_type_init(void)
{
    extern const OBJECT_TYPE *ObpProcessType;

    ObpProcessType = ob_create_type(&(OBJECT_TYPE){
        .name      = "Process",
        .body_size = sizeof(PROCESS_OBJECT),
        .on_close  = NULL,
        .on_delete = process_on_delete,
        .on_open   = NULL,
        .on_parse  = NULL,
    });

    if (!ObpProcessType)
        klog(LOG_ERROR, "ob", "Failed to register ObpProcessType");
}

/* --- Namespace integration ----------------------------------------------- */

void ob_process_attach(struct task *t, PROCESS_OBJECT *po)
{
    OBJECT_HEADER *hdr;
    void *ko_dir = NULL;
    char name_buf[32];
    uint64_t rflags;
    int installed = 0;

    if (!t || !po)
        return;

    po->task = t;
    po->pid  = t->pid;

    /* Synchronized install-or-reuse: if a concurrent lookup already installed
     * a canonical PROCESS_OBJECT on t, keep the winner instead of overwriting
     * it or leaking a second task-owned reference. */
    spin_lock_irqsave(&g_ob_process_lock, &rflags);
    if (!t->ob_process_obj) {
        ObReferenceObject(po);
        t->ob_process_obj = po;
        installed = 1;
    }
    spin_unlock_irqrestore(&g_ob_process_lock, rflags);

    if (!installed)
        return;

    /* Mark permanent while process is alive */
    hdr = OB_HEADER_FROM_BODY(po);
    hdr->flags |= OB_FLAG_PERMANENT;

    /* Insert into \KernelObjects\Process<PID> */
    snprintf(name_buf, sizeof(name_buf), "Process%u", t->pid);

    if (ObLookupObjectByName("\\KernelObjects", ObpDirectoryType, 0, &ko_dir) == 0
        && ko_dir) {
        if (ObInsertObject(po, name_buf, ko_dir) != 0) {
            OB_HEADER_FROM_BODY(po)->flags &= ~OB_FLAG_PERMANENT;
            klog(LOG_WARN, "ob", "Process%u not inserted -- namespace full?",
                 (uint64_t)t->pid);
        }
        ObDereferenceObject(ko_dir);
    } else {
        OB_HEADER_FROM_BODY(po)->flags &= ~OB_FLAG_PERMANENT;
        klog(LOG_WARN, "ob", "\\KernelObjects not found -- Process%u not inserted",
             (uint64_t)t->pid);
    }
}

void ob_process_create(struct task *t)
{
    PROCESS_OBJECT *po;

    if (!t)
        return;

    po = (PROCESS_OBJECT *)ob_alloc_object(ObpProcessType);
    if (!po) {
        klog(LOG_ERROR, "ob", "Failed to alloc Process object for PID %u",
             (uint64_t)t->pid);
        return;
    }

    ob_process_attach(t, po);

    /* Drop the creation ref -- the task-owned canonical ref and namespace hold
     * their own references. */
    ObDereferenceObject(po);
}

PROCESS_OBJECT *ob_process_get_or_create(struct task *t)
{
    uint64_t rflags;
    PROCESS_OBJECT *po;
    PROCESS_OBJECT *existing = NULL;

    if (!t)
        return NULL;

    spin_lock_irqsave(&g_ob_process_lock, &rflags);
    if (t->ob_process_obj && ObReferenceObjectSafe(t->ob_process_obj) == 0) {
        existing = (PROCESS_OBJECT *)t->ob_process_obj;
        spin_unlock_irqrestore(&g_ob_process_lock, rflags);
        return existing;
    }
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == TASK_DEAD) {
        spin_unlock_irqrestore(&g_ob_process_lock, rflags);
        return NULL;
    }
    spin_unlock_irqrestore(&g_ob_process_lock, rflags);

    /* Fallback if initial ob_process_create hit transient OOM: allocate one
     * wrapper and install it canonically under g_ob_process_lock so subsequent
     * opens always resolve to the exact same PROCESS_OBJECT. */
    po = (PROCESS_OBJECT *)ob_alloc_object(ObpProcessType);
    if (!po)
        return NULL;
    po->task = t;
    po->pid  = t->pid;

    spin_lock_irqsave(&g_ob_process_lock, &rflags);
    if (t->ob_process_obj && ObReferenceObjectSafe(t->ob_process_obj) == 0) {
        existing = (PROCESS_OBJECT *)t->ob_process_obj;
        spin_unlock_irqrestore(&g_ob_process_lock, rflags);
        ObDereferenceObject(po);
        return existing;
    }
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == TASK_DEAD) {
        spin_unlock_irqrestore(&g_ob_process_lock, rflags);
        ObDereferenceObject(po);
        return NULL;
    }
    ObReferenceObject(po); /* canonical task-owned reference */
    t->ob_process_obj = po;
    spin_unlock_irqrestore(&g_ob_process_lock, rflags);
    return po;
}

void ob_process_mark_dead(uint32_t pid)
{
    void *body = NULL;
    void *ko_dir = NULL;
    void *canon = NULL;
    char path[64];
    struct task *t = task_get_by_pid(pid);
    uint64_t rflags;

    snprintf(path, sizeof(path), "\\KernelObjects\\Process%u", pid);

    if (ObLookupObjectByName(path, ObpProcessType, 0, &body) == 0 && body) {
        ObMakeTemporaryObject(body);
        /* Mirror of ob_thread_mark_dead: -9 LEAK retrofit.
         * ObMakeTemporaryObject alone only clears PERMANENT; the
         * \KernelObjects directory still holds the PROCESS_OBJECT's
         * ref via the inserted entry node. Explicit unlink drops
         * both the entry allocation and the dir's ref. */
        if (ObLookupObjectByName("\\KernelObjects", ObpDirectoryType, 0,
                                 &ko_dir) == 0 && ko_dir) {
            ObpRemoveFromDirectory(ko_dir, body);
            ObDereferenceObject(ko_dir);  /* release lookup ref on dir */
        }
        ObDereferenceObject(body);  /* release lookup ref on body */
    }

    if (t) {
        spin_lock_irqsave(&g_ob_process_lock, &rflags);
        canon = t->ob_process_obj;
        t->ob_process_obj = NULL;
        spin_unlock_irqrestore(&g_ob_process_lock, rflags);
        if (canon)
            ObDereferenceObject(canon);
    }
}

void ob_process_abort_unpublished(struct task *t)
{
    void *body = NULL;
    void *ko_dir = NULL;
    void *canon = NULL;
    char path[64];
    uint64_t rflags;

    if (!t)
        return;

    snprintf(path, sizeof(path), "\\KernelObjects\\Process%u", t->pid);
    if (ObLookupObjectByName(path, ObpProcessType, 0, &body) == 0 && body) {
        ObMakeTemporaryObject(body);
        if (ObLookupObjectByName("\\KernelObjects", ObpDirectoryType, 0,
                                 &ko_dir) == 0 && ko_dir) {
            ObpRemoveFromDirectory(ko_dir, body);
            ObDereferenceObject(ko_dir);
        }
        ObDereferenceObject(body);
    }

    spin_lock_irqsave(&g_ob_process_lock, &rflags);
    canon = t->ob_process_obj;
    t->ob_process_obj = NULL;
    if (canon)
        ((PROCESS_OBJECT *)canon)->task = NULL;
    spin_unlock_irqrestore(&g_ob_process_lock, rflags);

    if (canon)
        ObDereferenceObject(canon);
}
