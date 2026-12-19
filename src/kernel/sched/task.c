/* ============================================================================
 * task.c -- Kernel thread scheduler (cooperative + preemptive)
 *
 * Round-robin scheduling with fixed time quantum. The PIT timer IRQ
 * calls schedule() to preempt tasks automatically. Tasks can also
 * call yield() for cooperative switching.
 *
 * Task 0 is the boot/main thread -- it uses the existing kernel stack
 * and is created implicitly by task_init().
 * ============================================================================ */

#include "kernel/sched/task.h"
#include "kernel/pm.h"
#include "kernel/test/test_usermode.h"  /* test_usermode_capture_begin -- KERNEL_TESTS
                                          * no-op in release builds */
#include "kernel/idt.h"
#include "kernel/gdt.h"
#include "kernel/smp.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/tlb.h"
#include "kernel/mm/kstack.h"
#include "libc/string.h"
#include "kernel/pe.h"
#include "kernel/mm/user_range.h"
#include "kernel/cpuid.h"
#include "kernel/cpu_regs.h"      /* CR0_TS */
#include "kernel/cpu_security.h"  /* cr0_write_safe (CR0 pin preservation) */
#include "kernel/klog.h"
#include "kernel/errno.h"
#include "kernel/exec.h"
#include "kernel/env.h"
#include "kernel/eif.h"
#include "kernel/ipc/signal.h"
#include "kernel/ipc/pgroup.h"       /* pgroup_note_exec, pgroup_jobctl_lock/unlock */
#include "kernel/ob/handle_table.h"
#include "kernel/ob/ob_process.h"
#include "kernel/sched/workqueue.h"
#include "kernel/ob/ob_thread.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_ns.h"
#include "kernel/ob/ob_section.h"  /* ObRundownSectionViews */
#include "kernel/nt/kusd.h"        /* kusd_map */
#include "kernel/security/token.h"  /* SeCreateSystemToken, NtDuplicateToken, primary-token API */
#include "kernel/nt/syscall_filter.h"
#include "kernel/nt/mitigation_policy.h"
#include "kernel/nt/pledge.h"       /* pledge_unveil_inherit / _teardown */
#include "kernel/nt/nt_unicode.h"   /* nt_utf8_to_wname: PEB strings */
#include "kernel/ob/ob_job.h"       /* ob_job_fork_inherit / _detach_task */
#include "kernel/quota/quota.h"     /* quota_task_init / quota_task_teardown */
#include "kernel/quota/quota_ledger.h" /* charge gate seal + ledger release */
#include "kernel/msr.h"
#include "kernel/ob/peb.h"
#include "kernel/ob/teb.h"
#include "kernel/acpi.h"
#include "kernel/timer.h"
#include "kernel/time/timer_resolution.h"  /* timer_resolution_release_process (death-path reap) */
#include "kernel/time/wall_clock.h"  /* KeQuerySystemTime / wall_clock_time_sourced (accounting CreateTime) */
#include "kernel/nt/filetime.h"      /* FILETIME_NOW_PLACEHOLDER (accounting CreateTime) */
#include "kernel/vectors.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/irql.h"
#include "kernel/elf.h"
#include "kernel/csprng.h"
#include "kernel/boot_init.h"
#include "kernel/boot_halt.h"  /* boot_halt: fatal SRM baseline failure */
#include "kernel/fs/vfs.h"     /* VFS_MAX_PATH: cwd cap must match the VFS boundary */

/* Pin the cwd cap to the VFS path cap so a cwd can always round-trip through
 * vfs_resolve_path / vfs_open without truncation (5-layer defense, layer 1). */
_Static_assert(TASK_CWD_MAX == VFS_MAX_PATH,
    "task cwd buffer must match VFS_MAX_PATH");

/* Use VECTOR_YIELD from vectors.h (single source of truth) */
#define YIELD_INT_VECTOR VECTOR_YIELD

/* --- Task table --- */
static struct task tasks[TASK_MAX];
static uint32_t num_tasks = 0;
static uint32_t current_task = 0;
static uint32_t current_thread = 0;  /* thread index within current task */

/* TLS allocation spinlock (definition below in TLS section) */
static spinlock_t tls_lock;

/* --- Preemptive scheduler state --- */
static volatile uint32_t sched_enabled = 0;
static volatile uint32_t sched_ticks = 0;    /* ticks since last switch */

#ifdef KERNEL_TESTS
uint32_t sched_test_slice_ticks(void)
{
    return sched_ticks;
}
#endif

/* Dedicated always-runnable idle thread (priority 39). Dispatched whenever
 * no real thread is runnable, so the scheduler never returns to a blocked or
 * dead caller when the run queue empties. Never enqueued in run_queue_t.
 * Its stack comes from kstack_alloc() in task_init() so it carries a real
 * guard page matching the kernel stack guard contract. */
static struct thread s_idle_thread;
static uint8_t *s_idle_stack_base = (uint8_t *)0;

static void idle_thread_entry(void)
{
    for (;;) {
        pm_idle_c1();
        /* In cooperative mode (sched_enabled == 0), yield immediately once an
         * IRQ has made any thread runnable so waiters never stall in idle. */
        if (sched_rq_bitmap_snapshot() != 0ULL)
            yield();
    }
}

struct thread *sched_idle_thread(void)
{
    return &s_idle_thread;
}

static inline struct thread *task_thread_slot(uint32_t pid, uint32_t tid)
{
    if (tid == SCHED_IDLE_TID)
        return &s_idle_thread;
    return &tasks[pid].threads[tid];
}

/* Forward declarations */
static uint64_t yield_irq_handler(struct interrupt_frame *frame);
uint64_t schedule_now(struct interrupt_frame *frame);
static uintptr_t sched_thread_root(uint32_t t, uint32_t th);
static void task_init_accounting(struct task *t);
static void task_init_rlimits_defaults(struct task *t);
static int task_inherit_primary_token(uint32_t parent_pid, ACCESS_TOKEN **out);

/* The rlimits[] array is indexed by the RLIMIT_* ABI values and its size must
 * stay pinned to the Linux UAPI count so a future getrlimit(resource) never
 * indexes out of bounds. */
_Static_assert(RLIM_NLIMITS == 16, "RLIM_NLIMITS must match Linux UAPI RLIM_NLIMITS");
_Static_assert(RLIMIT_RTTIME == RLIM_NLIMITS - 1, "RTTIME must be the last resource index");
_Static_assert(RLIMIT_AS < RLIM_NLIMITS, "every RLIMIT_* index must fit rlimits[]");

/* exec_pending stuck detection threshold (ticks).
 * If exec_pending has been set for more than this many ticks without the
 * task being scheduled in, the frame is stuck and will never be consumed.
 * Force-clear and log error so the task doesn't block forever. */
#define EXEC_PENDING_STUCK_TICKS 10

#ifdef KERNEL_TESTS
/* Witness the scheduler adopting a task's published exec frame, and check
 * -- once per boot, not once per switch -- that dispatch really is
 * BSP-only.
 *
 * The launcher's per-child loader evidence is bound to the child's slot
 * rather than to file-scope globals precisely so a late store cannot be
 * attributed to the next binary. That binding is sound on its own, but the
 * ORDERING of the inputs armed before publication still rests on the
 * single-dispatch invariant (one global current_task, APs do not run
 * scheduled tasks) -- num_tasks is a plain global that the scheduler reads
 * without an acquire, so placing the arming before the increment orders
 * nothing by the C memory model. That invariant is stated in comments at
 * several load-bearing sites and asserted at none, which is what makes it
 * dangerous: the day an AP dispatches, everything keeps working and the
 * evidence quietly starts lying.
 *
 * Checked HERE rather than on every context switch because this is where
 * the claim is actually made -- once per exec adoption -- so the guard
 * costs the scheduler nothing on the ordinary switch path. Reports rather
 * than halts: an unexpected dispatch CPU invalidates test evidence, which
 * is a loud diagnostic, not a reason to take the machine down inside an
 * interrupt handler. Latched so a broken invariant cannot flood the shared
 * klog budget and suppress the diagnostics around it.
 *
 * It is a DETECTOR, not a barrier, and the difference is deliberate: it
 * cannot make the arming ordering correct on an AP, only make its failure
 * visible instead of silent. Nothing here should be read as licensing the
 * plain-store publication above. */
static uint32_t s_utest_nonbsp_dispatch_reported;

/* Returns non-zero when the caller IS on the BSP, so a caller whose target
 * is only valid there can suppress its write instead of making one that
 * may land in another child's slot. */
int task_utest_report_nonbsp_dispatch(uint32_t pid, const char *where)
{
    struct per_cpu_data *cpu = smp_this_cpu();

    if (!cpu || cpu->cpu_id == 0)
        return 1;
    /* RELAXED is sufficient and honest: the latch publishes no data beyond
     * itself, so the exchange only needs to be indivisible, not ordered
     * against anything. A stronger order here would be exactly the kind of
     * unearned guarantee this section removed from the code it replaced. */
    if (!__atomic_exchange_n(&s_utest_nonbsp_dispatch_reported, 1u,
                             __ATOMIC_RELAXED)) {
        /* TASK_UTEST_PID_UNKNOWN rather than a fabricated 0: the one caller
         * that cannot name a pid is the one whose whole problem is that the
         * cursor it would have to ask is untrustworthy here. */
        if (pid == TASK_UTEST_PID_UNKNOWN)
            klog(LOG_ERROR, "sched",
                 "%s ran on CPU %u, not the BSP -- per-child loader "
                 "evidence ordering is no longer guaranteed",
                 where, (uint64_t)cpu->cpu_id);
        else
            klog(LOG_ERROR, "sched",
                 "PID %u: %s ran on CPU %u, not the BSP -- per-child loader "
                 "evidence ordering is no longer guaranteed",
                 (uint64_t)pid, where, (uint64_t)cpu->cpu_id);
    }
    return 0;
}

static void task_utest_note_frame_adopted(struct task *t)
{
    /* Reported but NOT suppressed, and the difference from the two
     * cursor-resolved sites is the whole point: this one is handed its
     * target explicitly (&tasks[next_task] from the scheduler), so it
     * marks the right slot on any CPU. Only the report is at risk
     * off-BSP, not the attribution. */
    (void)task_utest_report_nonbsp_dispatch(t->pid, "exec frame adoption");
    TASK_UTEST_LOADER_MARK_ADOPTED(t);
}
#define TASK_UTEST_NOTE_FRAME_ADOPTED(tp) task_utest_note_frame_adopted(tp)

/* The syscall-return adoption site, which resolves its task through the
 * GLOBAL cursor (`pid = current_task`) rather than being handed a pointer.
 * That puts it on the same side of the asymmetry as ring-3 syscall entry,
 * NOT with the two scheduler sites it otherwise resembles -- so it
 * suppresses off-BSP instead of marking a slot the cursor may have
 * misidentified. Kept as its own helper precisely so the two shapes cannot
 * be confused again: the distinction is which side resolves the target,
 * never which subsystem the call sits in. */
static void task_utest_note_frame_adopted_cursor(uint32_t pid)
{
    if (!task_utest_report_nonbsp_dispatch(pid,
                                           "exec frame adoption (syscall return)"))
        return;
    TASK_UTEST_LOADER_MARK_ADOPTED(&tasks[pid]);
}
#define TASK_UTEST_NOTE_FRAME_ADOPTED_CURSOR(pid) \
    task_utest_note_frame_adopted_cursor(pid)

/* PROVEN ring-3 execution, as opposed to the frame adoption above: the CPU
 * saved this CS when it took the syscall, so an RPL of 3 is its own record
 * that the interrupted instruction ran at user privilege. That closes the
 * half of the never-ran question adoption cannot: a binary that reached a
 * syscall demonstrably executed, so a later timeout is a hang in ITS code
 * rather than a loader or scheduler fault. */
int task_utest_cs_is_user(uint64_t cs)
{
    return (cs & SEL_RPL_MASK) == SEL_RPL_USER;
}

void task_utest_note_user_entry(uint64_t cs)
{
    struct task *t;

    if (!task_utest_cs_is_user(cs))
        return;
    /* Checked BEFORE resolving the cursor, and the write is SUPPRESSED
     * rather than merely reported when it fails.
     *
     * Unlike frame adoption, this site has no explicit target: it resolves
     * through the global current_task cursor, so a child syscalling on an
     * AP would read the BSP's cursor and set ANOTHER child's entered_user
     * -- reintroducing exactly the cross-invocation contamination this
     * section removes, through a write this section adds. Declining to
     * record leaves the field at its conservative zero (never-ran-leaning,
     * see u_record_verdict), which is a missing observation rather than a
     * false one attributed to an innocent binary. Binding this evidence
     * properly needs a per-CPU current-task identity, owned by the
     * per-CPU run-queue work in 03-memory-concurrency/TODO-07. */
    if (!task_utest_report_nonbsp_dispatch(TASK_UTEST_PID_UNKNOWN,
                                           "ring-3 syscall entry"))
        return;
    t = task_current();
    if (t)
        TASK_UTEST_LOADER_MARK_ENTERED_USER(t);
}
#else
#define TASK_UTEST_NOTE_FRAME_ADOPTED(tp) ((void)(tp))
#define TASK_UTEST_NOTE_FRAME_ADOPTED_CURSOR(pid) ((void)(pid))
#endif /* KERNEL_TESTS */

/* --- Task wrapper ---
 * New tasks start execution here. When the entry function returns,
 * we mark the task as dead and halt forever (scheduler will skip us). */
static void task_wrapper(void)
{
    /* The entry function pointer is stored in r12 by task_create.
     * switch_context restores r12, so we can call it here. */
    task_entry_t entry;
    __asm__ volatile("mov %%r12, %0" : "=r"(entry));

    entry();

#ifdef KERNEL_TESTS
    /* A task whose entry returns normally dies HERE rather than through
     * task_exit, so this is its own death transition and takes the capture
     * snapshot before anything is published dead. */
    task_utest_cap_note_task_death(&tasks[current_task]);
#endif
    /* Log before disabling interrupts and publishing DEAD so a synchronous
     * disk-log flush never runs after THREAD_DEAD is visible. Keep interrupts
     * masked across publication, teardown, and parent wakeup so a timer tick
     * cannot strand a parent waiting in task_waitpid. */
    klog(LOG_DEBUG, "sched", "Task %u (\"%s\") exited",
           (uint64_t)tasks[current_task].pid,
           tasks[current_task].name ? tasks[current_task].name : "?");
    __asm__ volatile("cli");

    /* Task finished. Main thread DEAD under its APC lock FIRST (before
     * TASK_DEAD is visible) so no cross-thread KeInsertQueueApc can enqueue
     * onto a dead process's thread-0 in the window between the stores. */
    {
        uint64_t af;
        spin_lock_irqsave(&tasks[current_task].threads[0].apc_lock, &af);
        tasks[current_task].threads[0].state = THREAD_DEAD;
        spin_unlock_irqrestore(&tasks[current_task].threads[0].apc_lock, af);
    }
    /* Run RundownRoutine for any APCs still queued on the dead main thread. */
    apc_rundown_thread(&tasks[current_task].threads[0]);
    sched_task_retire_all(&tasks[current_task]);
    task_death_teardown(&tasks[current_task]);
    task_wake_waiting_parent(current_task);

    /* Same IRQL-cleanup as task_exit: see the long comment in task_exit
     * below. Forces PASSIVE because this thread only yields from here
     * on, and never returns through the IDT's irql_restore block.
     * Forced (unbalanced) lower -- counted + classified, see task_exit. */
    KeLowerIrqlForced(PASSIVE_LEVEL, "task_wrapper");

    /* Yield forever -- yield() via INT 0x81 always works,
     * whether preemptive scheduler is enabled or not. */
    for (;;) {
        yield();
        __asm__ volatile("sti; hlt; cli");
    }
}

/* --- Per-thread FPU/SIMD + PKRU helpers (ARCH: x86-64) ---
 *
 * Alignment requirements (x86-64 SDM):
 *   XSAVE/XRSTOR:   64-byte aligned (else #GP)
 *   FXSAVE/FXRSTOR: 16-byte aligned (else #GP)
 *   XSAVEOPT:       64-byte aligned (else #GP)
 *
 * Current allocation uses pmm_alloc_run() which returns page-aligned (4096-byte)
 * addresses, satisfying all requirements. The runtime alignment check catches
 * any future allocator change immediately.
 */

#define XSAVE_ALIGN     64u  /* XSAVE/XRSTOR minimum alignment */
#define FXSAVE_SIZE     512u /* legacy FXSAVE area size */

/* Compile-time: XSAVE alignment must be power of 2 and >= 64 */
_Static_assert(XSAVE_ALIGN == 64u, "XSAVE requires 64-byte alignment (x86-64 SDM)");
_Static_assert((XSAVE_ALIGN & (XSAVE_ALIGN - 1u)) == 0u, "XSAVE_ALIGN must be power of 2");

#ifdef KERNEL_TESTS
static struct thread * volatile s_test_fail_xsave_target = (struct thread *)0;
static volatile uint32_t s_test_fail_xsave_alloc = 0;
static volatile uint64_t s_test_xsave_live_pages = 0;
static volatile uint64_t s_test_xsave_free_events = 0;
static volatile uint64_t s_test_xsave_alloc_attempts = 0;
static volatile uint32_t s_test_last_nm_cpl = 0xFFFFFFFFu;

void sched_test_fail_next_xsave_alloc(struct thread *target, uint32_t count)
{
    /* Store target before count (RELEASE) so thread_alloc_xsave seeing count>0
     * always observes the matching target pointer. */
    __atomic_store_n(&s_test_fail_xsave_target, target, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_fail_xsave_alloc, count, __ATOMIC_RELEASE);
}

uint32_t sched_test_xsave_fail_remaining(void)
{
    return __atomic_load_n(&s_test_fail_xsave_alloc, __ATOMIC_ACQUIRE);
}

uint64_t sched_test_xsave_live_pages(void)
{
    return __atomic_load_n(&s_test_xsave_live_pages, __ATOMIC_ACQUIRE);
}

uint64_t sched_test_xsave_free_events(void)
{
    return __atomic_load_n(&s_test_xsave_free_events, __ATOMIC_ACQUIRE);
}

uint64_t sched_test_xsave_alloc_attempts(void)
{
    return __atomic_load_n(&s_test_xsave_alloc_attempts, __ATOMIC_ACQUIRE);
}

uint32_t sched_test_last_nm_cpl(void)
{
    return __atomic_load_n(&s_test_last_nm_cpl, __ATOMIC_ACQUIRE);
}
#endif

/* Check the executing CPU's live CR4.PKE bit (rather than the all-CPU
 * pku_enabled policy intersection) so BSP threads still preserve hardware PKRU
 * even if an AP has narrower capabilities. */
static inline int fpu_pku_active(void)
{
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    return (cr4 & CR4_PKE) != 0u;
}

static inline uint32_t fpu_read_pkru(void)
{
    uint32_t eax, edx;
    __asm__ volatile ("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0u));
    return eax;
}

static inline void fpu_write_pkru(uint32_t val)
{
    __asm__ volatile ("wrpkru" : : "a"(val), "c"(0u), "d"(0u) : "memory");
}

static inline void fpu_set_cr0_ts(void)
{
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= CR0_TS;
    cr0_write_safe(cr0);    /* preserve pinned CR0.WP */
}

static inline void fpu_load_area(const void *area)
{
    extern struct cpu_features g_cpu;
    if (cpu_has(CPU_FEATURE_XSAVE)) {
        uint64_t xcr0 = g_cpu.xcr0_active;
        __asm__ volatile ("xrstor64 %0" : :
            "m"(*(const uint8_t *)area),
            "a"((uint32_t)xcr0),
            "d"((uint32_t)(xcr0 >> 32)) : "memory");
    } else {
        __asm__ volatile ("fxrstor64 %0" : :
            "m"(*(const uint8_t *)area) : "memory");
    }
}

static inline void fpu_save_thread(struct thread *thr, int pku_on)
{
    extern struct cpu_features g_cpu;
    if (!thr)
        return;

    /* RDPKRU operates independently of CR0.TS, so preserve per-thread PKRU
     * even before the thread executes its first SIMD/x87 instruction. */
    if (pku_on)
        thr->pkru = fpu_read_pkru();

    if (thr->fpu_used && thr->xsave_area) {
        /* CLTS before save: FXSAVE/XSAVE fault #NM when CR0.TS=1
         * (Intel SDM Vol. 3A Section 2.5: TS affects ALL FPU instructions).
         * Use 64-bit REX.W forms so x87 FIP/FDP preserve full 64-bit addresses
         * (PE images above 4 GiB such as 0x140000000). */
        __asm__ volatile ("clts");
        if (cpu_has(CPU_FEATURE_XSAVE)) {
            uint64_t xcr0 = g_cpu.xcr0_active;
            uint32_t lo = (uint32_t)xcr0;
            uint32_t hi = (uint32_t)(xcr0 >> 32);
            if (cpu_has(CPU_FEATURE_XSAVEOPT))
                __asm__ volatile ("xsaveopt64 %0" : "=m"(*(uint8_t *)thr->xsave_area)
                                  : "a"(lo), "d"(hi) : "memory");
            else
                __asm__ volatile ("xsave64 %0" : "=m"(*(uint8_t *)thr->xsave_area)
                                  : "a"(lo), "d"(hi) : "memory");
        } else {
            __asm__ volatile ("fxsave64 %0" : "=m"(*(uint8_t *)thr->xsave_area) : : "memory");
        }
    }
}

static inline void fpu_restore_or_defer_thread(struct thread *thr, int pku_on)
{
    if (!thr) {
        fpu_set_cr0_ts();
        return;
    }

    if (thr->fpu_used && thr->xsave_area) {
        /* CLTS before restore -- XRSTOR/FXRSTOR fault with #NM when CR0.TS=1 */
        __asm__ volatile ("clts");
        fpu_load_area(thr->xsave_area);
    } else {
        /* Defer FPU: next FPU/SIMD use faults #NM and loads clean state */
        fpu_set_cr0_ts();
    }

    /* Establish per-thread PKRU regardless of lazy FPU state (and ensure it
     * matches thr->pkru even if xsaveopt init-optimization omitted PKRU). */
    if (pku_on)
        fpu_write_pkru(thr->pkru);
}

/* Allocate a 64-byte-aligned XSAVE/FXSAVE buffer without initializing its
 * payload (used directly by fork before copying the parent snapshot, and by
 * thread_alloc_xsave_with_pku before writing fresh architectural defaults). */
static int thread_alloc_xsave_raw(struct thread *thr)
{
    extern struct cpu_features g_cpu;
    uint32_t size, pages;
    void *area;

    if (!thr)
        return -1;
    if (thr->xsave_area)
        return 0;  /* already allocated */

#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_xsave_alloc_attempts, 1u, __ATOMIC_ACQ_REL);
    {
        struct thread *tgt = __atomic_load_n(&s_test_fail_xsave_target, __ATOMIC_ACQUIRE);
        if (tgt && (tgt == thr || tgt == thread_current())) {
            uint32_t armed = __atomic_load_n(&s_test_fail_xsave_alloc, __ATOMIC_ACQUIRE);
            while (armed > 0u) {
                if (__atomic_compare_exchange_n(&s_test_fail_xsave_alloc, &armed,
                                                armed - 1u, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return -1;
            }
        }
    }
#endif

    size = g_cpu.xsave_size_max;
    if (size == 0u)
        size = FXSAVE_SIZE;  /* fallback: legacy FXSAVE size */

    /* Round up to page boundary -- PMM returns page-aligned (4096),
     * which satisfies the 64-byte XSAVE alignment requirement. */
    pages = (size + 4095u) / 4096u;
    area = pmm_alloc_run(pages);
    if (!area)
        return -1;

    /* Runtime alignment verify: #GP if this invariant is broken. */
    if ((uintptr_t)area & (XSAVE_ALIGN - 1u)) {
        klog(LOG_FATAL, "sched",
             "XSAVE area at %p not 64-byte aligned -- #GP on save/restore",
             (uint64_t)(uintptr_t)area);
        pmm_free_run(area, pages);
        return -1;
    }

    thr->xsave_area  = area;
    thr->xsave_pages = pages;
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_test_xsave_live_pages, (uint64_t)pages, __ATOMIC_ACQ_REL);
#endif
    return 0;
}

static void thread_init_xsave_defaults(struct thread *thr, int pku_on)
{
    extern struct cpu_features g_cpu;
    uint32_t size = g_cpu.xsave_size_max ? g_cpu.xsave_size_max : FXSAVE_SIZE;
    uint8_t *p = (uint8_t *)thr->xsave_area;
    uint32_t i;

    /* Zero the buffer with a scalar loop (no SSE inside #NM), then set
     * architectural defaults. */
    for (i = 0; i < thr->xsave_pages * 4096u; i++)
        p[i] = 0;

    /* FCW at offset 0 in FXSAVE/XSAVE layout (Intel SDM Vol. 1 Table 10-2).
     * Default 0x037F = all x87 exceptions masked, double precision,
     * round-to-nearest (same as FINIT). */
    *(uint16_t *)(p + 0) = 0x037Fu;

    /* MXCSR at offset 24 in FXSAVE/XSAVE layout (Intel SDM Vol. 1 Table 10-2).
     * Default 0x1F80 = all SIMD exceptions masked. */
    *(uint32_t *)(p + 24) = 0x1F80u;

    /* Set XSTATE_BV header: bit 0 = x87 initial state present */
    if (size >= FXSAVE_SIZE + 64u)
        p[FXSAVE_SIZE] = 0x01u;

    /* PKRU initial value: preserve thr->pkru (THREAD_PKRU_DEFAULT unless
     * the thread already executed WRPKRU prior to its first SIMD op). */
    if (pku_on &&
        g_cpu.pkru_xsave_offset > 0u &&
        size >= 4u &&
        g_cpu.pkru_xsave_offset <= size - 4u) {
        *(uint32_t *)(p + g_cpu.pkru_xsave_offset) = thr->pkru;
        if (size >= FXSAVE_SIZE + 64u) {
            uint64_t *xstate_bv = (uint64_t *)(p + FXSAVE_SIZE);
            *xstate_bv |= (1ULL << 9);
        }
    }
}

static int thread_alloc_xsave_with_pku(struct thread *thr, int pku_on)
{
    int had_area = (thr && thr->xsave_area != (void *)0);
    if (thread_alloc_xsave_raw(thr) != 0)
        return -1;
    if (!had_area)
        thread_init_xsave_defaults(thr, pku_on);
    return 0;
}

int thread_alloc_xsave(struct thread *thr)
{
    return thread_alloc_xsave_with_pku(thr, fpu_pku_active());
}

void thread_free_xsave(struct thread *thr)
{
    void *area;
    uint32_t pages;

    if (!thr)
        return;

    area  = thr->xsave_area;
    pages = thr->xsave_pages;
    thr->xsave_area  = (void *)0;
    thr->xsave_pages = 0;
    thr->fpu_used    = 0;
    thr->pkru        = THREAD_PKRU_DEFAULT;

    if (area && pages > 0u) {
        pmm_free_run(area, pages);
#ifdef KERNEL_TESTS
        __atomic_fetch_sub(&s_test_xsave_live_pages, (uint64_t)pages, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&s_test_xsave_free_events, 1u, __ATOMIC_ACQ_REL);
#endif
    }
}

void task_alloc_xsave(struct task *t)
{
    if (!t)
        return;
    (void)thread_alloc_xsave(&t->threads[0]);
}

/* --- #NM handler: lazy per-thread FPU allocation on first SIMD/FP use --- */

static uint64_t nm_handler(struct interrupt_frame *frame)
{
    struct thread *thr = task_thread_slot(current_task, current_thread);
    int pku_on;

    if (!thr) {
        fpu_set_cr0_ts();
        boot_halt("nm_handler: invalid current thread slot");
    }

    /* Sample local CR4.PKE once for this fault (never changes mid-handler). */
    pku_on = fpu_pku_active();

    /* Preserve any WRPKRU executed by this thread before its first SIMD op. */
    if (pku_on)
        thr->pkru = fpu_read_pkru();

    if (!thr->fpu_used || !thr->xsave_area) {
        /* First FPU use -- allocate and load clean per-thread FPU state.
         * pmm_alloc_contiguous() already handles concurrent releases internally
         * (PMM_SCAN_RESTARTS via sp->gen); do not repeat a full PMM scan with
         * interrupts disabled after definitive exhaustion. Fail closed: never
         * set fpu_used=1 and never return with CR0.TS cleared over stale state. */
        if (thread_alloc_xsave_with_pku(thr, pku_on) != 0) {
            fpu_set_cr0_ts();
#ifdef KERNEL_TESTS
            __atomic_store_n(&s_test_last_nm_cpl, (uint32_t)(frame->cs & 3u), __ATOMIC_RELEASE);
#endif
            klog(LOG_ERROR, "sched",
                 "nm_handler: XSAVE alloc failed for PID %u TID %u -- failing closed",
                 (uint64_t)current_task, (uint64_t)current_thread);
            if (current_thread != SCHED_IDLE_TID) {
                if (current_thread > 0u)
                    thread_exit(-1);
                else if (current_task > 0u)
                    task_exit(-1);
            }
            boot_halt("nm_handler: XSAVE alloc failed on system/idle thread");
        }

        __asm__ volatile ("clts");
        fpu_load_area(thr->xsave_area);
        if (pku_on)
            fpu_write_pkru(thr->pkru);
        thr->fpu_used = 1u;
    } else {
        /* Already owns an initialized buffer; restore it cleanly. */
        __asm__ volatile ("clts");
        fpu_load_area(thr->xsave_area);
        if (pku_on)
            fpu_write_pkru(thr->pkru);
    }

    return (uint64_t)frame;
}
_Static_assert(FXSAVE_SIZE == 512, "FXSAVE area is 512 bytes (x86-64 SDM)");

/* --- Public API --- */

boot_result_t task_init(void)
{
    uint32_t i, j;

    for (i = 0; i < TASK_MAX; i++) {
        tasks[i].pid = 0;
        tasks[i].state = TASK_DEAD;
        tasks[i].rsp = 0;
        tasks[i].stack_base = (uint8_t *)0;
        tasks[i].kernel_rsp = 0;
        tasks[i].user_stack_base = (uint8_t *)0;
        tasks[i].name = (const char *)0;
        tasks[i].parent_pid = 0;
        tasks[i].pgid = 0;        /* clear stale group/session on slot reuse; */
        tasks[i].sid = 0;         /* PID 0 (set below) legitimately leads session 0 */
        tasks[i].has_execed = 0;
        tasks[i].exit_status = 0;
        tasks[i].wait_pid = -1;
        tasks[i].exec_pending = 0;
        tasks[i].stack_pending_free = (uint8_t *)0;
        tasks[i].cr3 = 0;
        tasks[i].kernel_gs_base = 0;
        tasks[i].tls_bitmap = 0;
        tasks[i].tls_expansion_allocated = 0;
        {
            uint32_t w;
            for (w = 0; w < TLS_EXPANSION_BITMAP_WORDS; w++)
                tasks[i].tls_expansion_bitmap[w] = 0;
        }
        tasks[i].handle_table.entries  = NULL;
        tasks[i].handle_table.capacity = 0;
        tasks[i].handle_table.count    = 0;
        tasks[i].cwd[0] = '\0';
        {
            spinlock_t init = SPINLOCK_INIT;
            tasks[i].cwd_lock = init;
            tasks[i].rlimit_lock = init;
            tasks[i].unveil_lock = init;
        }
        /* Per-process environment + argv: NULL until env_init_defaults /
         * task_set_argv populate them. environ_lock is a mutex (init once here;
         * slots are never reused without a task_cleanup env_free in between). */
        tasks[i].environ = NULL;
        tasks[i].environ_count = 0;
        tasks[i].environ_bytes = 0;
        tasks[i].argv = NULL;
        tasks[i].argc = 0;
        mutex_init(&tasks[i].environ_lock, "environ");
        mutex_init(&tasks[i].chdir_lock, "chdir");   /* SetCurrentDirectory commit txn */
        tasks[i].quota_policy_lock.flag = 0;   /* ProcessQuotaLimits commit txn */
        quota_policy_reset(&tasks[i]);
        tasks[i].pledge_mask = 0;
        tasks[i].unveil_list = (struct unveil_entry *)0;
        tasks[i].unveil_locked = 0;
        tasks[i].unveil_active = 0;
        tasks[i].unveil_gen = 0;
        tasks[i].job = NULL;
        tasks[i].job_lock.flag = 0;
        event_init(&tasks[i].exit_event, "task_exit", EVENT_MANUAL_RESET, 0);
        tasks[i].ob_process_obj = NULL;
        tasks[i].published = (i == 0u) ? 1u : 0u;
        tasks[i].num_threads = 0;
        for (j = 0; j < THREAD_MAX; j++) {
            tasks[i].threads[j].id = 0;
            tasks[i].threads[j].state = THREAD_DEAD;
            tasks[i].threads[j].pledge_pending = 0;
#ifdef KERNEL_TESTS
            thread_utest_cap_reset(&tasks[i].threads[j]);
#endif
            tasks[i].threads[j].rsp = 0;
            tasks[i].threads[j].stack_base = (uint8_t *)0;
            tasks[i].threads[j].stack_size = 0;
            tasks[i].threads[j].parent_task = 0;
            tasks[i].threads[j].exit_status = 0;
            tasks[i].threads[j].join_tid = -1;
            tasks[i].threads[j].event_blocked_on = (struct event *)0;
            tasks[i].threads[j].kernel_rsp = 0;
            tasks[i].threads[j].kernel_stack_base = (uint8_t *)0;
            tasks[i].threads[j].kernel_stack_pages = 0;
            tasks[i].threads[j].user_stack_va = 0;
            tasks[i].threads[j].user_stack_pages = 0;
            tasks[i].threads[j].kernel_exception_list = (struct ki_exception_registration *)0;
            tasks[i].threads[j].xsave_area = (void *)0;
            tasks[i].threads[j].xsave_pages = 0;
            tasks[i].threads[j].pkru = THREAD_PKRU_DEFAULT;
            tasks[i].threads[j].fpu_used = 0;
            tasks[i].threads[j].root_override = 0;
            tasks[i].threads[j].sched_prio = (uint8_t)SCHED_PRIO_IDLE;
            tasks[i].threads[j].sched_base_prio = (uint8_t)SCHED_PRIO_IDLE;
            memset(tasks[i].threads[j].sched_pi_counts, 0,
                   sizeof(tasks[i].threads[j].sched_pi_counts));
            tasks[i].threads[j].suspended_while_blocked = 0;
            tasks[i].threads[j].rq_queued = 0;
            tasks[i].threads[j].rq_prio = 0;
            tasks[i].threads[j].rq_cpu = 0;
            tasks[i].threads[j].rq_owner = (run_queue_t *)0;
            tasks[i].threads[j].rq_next = (struct thread *)0;
            tasks[i].threads[j].rq_prev = (struct thread *)0;
        }
    }

    /* Task 0: the current boot/main thread.
     * Its stack is the existing kernel boot stack -- we don't allocate one.
     * RSP will be saved by switch_context/schedule when it first yields. */
    tasks[0].pid = 0;
    tasks[0].state = TASK_RUNNING;
    tasks[0].stack_base = (uint8_t *)0;  /* boot stack, don't free */
    tasks[0].name = "main";
    task_set_cwd(&tasks[0], "C:\\");     /* system process starts at the boot drive root */
    task_init_accounting(&tasks[0]);     /* PID 0 accrues time too; stamp its CreateTime */
    task_init_rlimits_defaults(&tasks[0]); /* PID 0 is the one true source of default limits */
    num_tasks = 1;
    current_task = 0;

    /* Thread 0 = main thread (implicit, uses task's own stack) */
    tasks[0].threads[0].id = 0;
    tasks[0].threads[0].state = THREAD_RUNNING;
    tasks[0].threads[0].stack_base = (uint8_t *)0;  /* boot stack */
    tasks[0].threads[0].stack_size = 0;
    tasks[0].threads[0].parent_task = 0;
    tasks[0].threads[0].join_tid = -1;
    tasks[0].threads[0].event_blocked_on = (struct event *)0;
    tasks[0].threads[0].priority        = sched_prio_to_nt((uint8_t)SCHED_PRIO_KERNEL);
    tasks[0].threads[0].base_priority   = tasks[0].threads[0].priority;
    tasks[0].threads[0].sched_prio      = (uint8_t)SCHED_PRIO_KERNEL;
    tasks[0].threads[0].sched_base_prio = (uint8_t)SCHED_PRIO_KERNEL;
    memset(tasks[0].threads[0].sched_pi_counts, 0,
           sizeof(tasks[0].threads[0].sched_pi_counts));
    tasks[0].threads[0].suspended_while_blocked = 0;
    tasks[0].threads[0].rq_queued = 0;
    tasks[0].threads[0].rq_prio   = 0;
    tasks[0].threads[0].rq_cpu    = 0;
    tasks[0].threads[0].rq_owner  = (run_queue_t *)0;
    tasks[0].threads[0].rq_next   = (struct thread *)0;
    tasks[0].threads[0].rq_prev   = (struct thread *)0;

    /* Initialize the dedicated always-runnable idle thread (priority 39) on a
     * guarded kstack_alloc run matching the kernel stack guard contract. */
    {
        uint8_t *istack = (uint8_t *)kstack_alloc(THREAD_STACK_SIZE / 4096u, "GUARD: kernel idle stack overflow");
        uint64_t *isp;
        uint64_t idle_rsp_after;

        if (!istack) {
            klog(LOG_FATAL, "sched", "task_init: cannot allocate guarded idle stack");
            return BOOT_FATAL;
        }
        s_idle_stack_base = istack;
        isp = (uint64_t *)(istack + THREAD_STACK_SIZE);   /* interrupts run on it too */
        isp = (uint64_t *)((uint64_t)isp & ~0xFULL);
        idle_rsp_after = (uint64_t)isp;
        isp -= 22;
        memset(isp, 0, 22 * sizeof(uint64_t));
        isp[17] = (uint64_t)idle_thread_entry;
        isp[18] = GDT_KERNEL_CODE;
        isp[19] = 0x202;
        isp[20] = idle_rsp_after;
        isp[21] = GDT_KERNEL_DATA;

        memset(&s_idle_thread, 0, sizeof(s_idle_thread));
        s_idle_thread.id              = SCHED_IDLE_TID;
        s_idle_thread.state           = THREAD_READY;
        s_idle_thread.rsp             = (uint64_t)isp;
        s_idle_thread.stack_base      = istack;
        s_idle_thread.stack_size      = THREAD_STACK_SIZE;
        s_idle_thread.parent_task     = 0;
        s_idle_thread.join_tid        = -1;
        s_idle_thread.sched_prio      = (uint8_t)SCHED_PRIO_IDLE;
        s_idle_thread.sched_base_prio = (uint8_t)SCHED_PRIO_IDLE;
        memset(s_idle_thread.sched_pi_counts, 0,
               sizeof(s_idle_thread.sched_pi_counts));
        s_idle_thread.priority        = sched_prio_to_nt((uint8_t)SCHED_PRIO_IDLE);
        s_idle_thread.base_priority   = s_idle_thread.priority;
        s_idle_thread.pkru            = THREAD_PKRU_DEFAULT;
    }
    tasks[0].threads[0].teb = (void *)0;
    tasks[0].threads[0].kernel_gs_base = 0;
    /* APC state for the main thread (tasks[] is BSS-zero, so the apc_lock is a
     * valid unlocked spinlock; explicit reset + the one-time init log). */
    apc_thread_init(&tasks[0].threads[0].apc_state, &tasks[0]);
    tasks[0].threads[0].kernel_apc_disable  = 0;
    tasks[0].threads[0].special_apc_disable = 0;
    klog(LOG_INFO, "apc", "initialized per-thread APC queues");
    tasks[0].num_threads = 1;

    /* Initialize signal state for PID 0 */
    signal_init_task(&tasks[0].signals);

    /* Initialize handle table for PID 0 */
    ob_handle_table_init(&tasks[0].handle_table);

    /* Initialize 40-level O(1) per-CPU priority run queues */
    sched_init();

    klog(LOG_DEBUG, "sched", "Scheduler initialized (PID 0 = main, quantum = %u ticks)",
           (uint64_t)SCHED_QUANTUM);

    /* Register the yield software interrupt handler (INT 0x81) */
    idt_register_handler(YIELD_INT_VECTOR, yield_irq_handler);

    /* Register #NM handler for lazy FPU (vector 7 = Device Not Available).
     * Must be unconditional -- schedule() sets CR0.TS on all platforms,
     * including TCG where XSAVE is absent but SSE2 SIMD is used. */
    idt_register_handler(7, nm_handler);

    /* Establish the initial running thread's (PID 0 TID 0) deferred FPU and
     * default PKRU state immediately so PID 0 obeys the exact same lazy
     * ownership invariant as subsequently dispatched threads. */
    fpu_set_cr0_ts();
    if (fpu_pku_active())
        fpu_write_pkru(THREAD_PKRU_DEFAULT);

    return BOOT_OK;
}

/* Initialize the per-process accounting fields (times, I/O, ctxsw) on a fresh
 * or reused task slot, by task_create() and task_fork() alike.
 * create_time_filetime is a STABLE absolute FILETIME captured ONLY when the wall
 * clock was sourced from real hardware; otherwise FILETIME_NOW_PLACEHOLDER, so a
 * later KeSetSystemTime/NTP step cannot retroactively move an old CreateTime.
 * Runs single-threaded at creation (the slot is not yet schedulable), so plain
 * stores are correct here; the counters become __atomic RELAXED once the task
 * can run and the tick ISR / I/O paths touch them. */
static void task_init_accounting(struct task *t)
{
    t->create_time_ns = uptime_ns();
    t->create_time_filetime = wall_clock_time_sourced()
                                  ? KeQuerySystemTime()
                                  : FILETIME_NOW_PLACEHOLDER;
    t->user_time_ns   = 0;
    t->kernel_time_ns = 0;
    t->io_read_count  = 0;
    t->io_read_bytes  = 0;
    t->io_write_count = 0;
    t->io_write_bytes = 0;
    t->vol_ctxsw      = 0;
    t->invol_ctxsw    = 0;
    /* EVERY cumulative metric resets here, not just the original six: tasks[]
     * slots are REUSED, so a counter left standing is inherited by the next
     * process in that slot and reported as its own. The saturating subtract in
     * task_acct_delta_since() assumes exactly this reset -- a baseline taken
     * against a stale-high counter reports no contribution instead of the
     * member's real usage, silently zeroing a job's aggregate. */
    t->io_other_count = 0;
    t->io_other_bytes = 0;
    t->wakeup_count   = 0;
    t->timer_create_count = 0;
    t->except_telem_rate = 0;   /* s16 telemetry: window=0 => first event opens a fresh window */
}

/* Stamp the sane per-process rlimit defaults. Called for PID 0 ONLY; every other
 * task inherits its creator's limits via task_rlimit_inherit(), so a process that
 * irreversibly lowered a hard limit cannot spawn a child with fresh, higher
 * defaults. Runs single-threaded at PID 0 setup, so no lock is taken here. */
static void task_init_rlimits_defaults(struct task *t)
{
    int i;
    for (i = 0; i < RLIM_NLIMITS; i++) {
        t->rlimits[i].rlim_cur = RLIM_INFINITY;
        t->rlimits[i].rlim_max = RLIM_INFINITY;
    }
    t->rlimits[RLIMIT_STACK].rlim_cur   = RLIMIT_DEFAULT_STACK_CUR;
    t->rlimits[RLIMIT_CORE].rlim_cur    = 0;                       /* no core dumps by default */
    t->rlimits[RLIMIT_NOFILE].rlim_cur  = RLIMIT_DEFAULT_NOFILE_CUR;
    t->rlimits[RLIMIT_NOFILE].rlim_max  = RLIMIT_DEFAULT_NOFILE_MAX;
    /* MEMLOCK carries a FINITE hard ceiling: an unprivileged raise of the soft
     * limit is capped at the hard limit, so leaving rlim_max at RLIM_INFINITY
     * would let any process restore an unbounded pin allowance. Match Linux
     * (soft == hard == 8 MiB for the unprivileged default). */
    t->rlimits[RLIMIT_MEMLOCK].rlim_cur = RLIMIT_DEFAULT_MEMLOCK_CUR;
    t->rlimits[RLIMIT_MEMLOCK].rlim_max = RLIMIT_DEFAULT_MEMLOCK_MAX;
}

/* Copy the creator's full rlimit array into a fresh child slot. Snapshots the
 * parent under its rlimit_lock (an SMP-coherent read; uncontended on the single
 * CPU today). The child is not yet published (num_tasks not yet bumped), so it
 * needs no lock of its own. Copying ALL RLIM_NLIMITS entries also guarantees a
 * reused slot never inherits a prior tenant's limits. */
void task_rlimit_inherit(struct task *child, struct task *parent)
{
    uint64_t flags;
    int i;
    spin_lock_irqsave(&parent->rlimit_lock, &flags);
    for (i = 0; i < RLIM_NLIMITS; i++)
        child->rlimits[i] = parent->rlimits[i];
    spin_unlock_irqrestore(&parent->rlimit_lock, flags);
}

/* --- Per-process mitigation policy (mitigation_flags) -------------------- */

void task_mitigation_apply(struct task *t, uint64_t add_mask)
{
    /* Monotonic OR: acquire-release RMW so a concurrent setter on another CPU
     * cannot lose a bit (a plain t->mitigation_flags |= mask would). */
    __atomic_fetch_or(&t->mitigation_flags, add_mask, __ATOMIC_ACQ_REL);
}

uint64_t task_mitigation_get(struct task *t)
{
    return __atomic_load_n(&t->mitigation_flags, __ATOMIC_ACQUIRE);
}

int task_mitigation_child_set(struct task *t, uint32_t child_flags)
{
    if (child_flags & PROC_MIT_CHILD_NO_CHILD_CREATION) {
        task_mitigation_apply(t, MIT_NO_CHILD_PROCESS);
        return 0;
    }
    /* The request omits NoChildProcessCreation. If the policy is already set,
     * this is an attempt to clear an irreversible restriction -- refuse it. */
    if (task_mitigation_get(t) & MIT_NO_CHILD_PROCESS)
        return -1;
    return 0;  /* not set, not being set: benign no-op */
}

int task_rlimit_get(struct task *t, int resource, rlimit_t *out)
{
    uint64_t flags;
    if (!t || !out || resource < 0 || resource >= RLIM_NLIMITS) {
        if (out) {
            out->rlim_cur = 0;
            out->rlim_max = 0;
        }
        return RLIMIT_ERR_INVAL;
    }
    spin_lock_irqsave(&t->rlimit_lock, &flags);
    *out = t->rlimits[resource];
    spin_unlock_irqrestore(&t->rlimit_lock, flags);
    return RLIMIT_OK;
}

int task_rlimit_set(struct task *t, int resource, const rlimit_t *nl,
                    int caller_privileged)
{
    uint64_t flags;
    rlimit_t want;
    int rc = RLIMIT_OK;

    if (!t || !nl || resource < 0 || resource >= RLIM_NLIMITS)
        return RLIMIT_ERR_INVAL;
    /* Single copy-in: validate, authorize, and commit the SAME snapshot so a
     * concurrent writer (or a future user-copy boundary) cannot present an
     * allowed value at the check and a different one at the commit. A userspace
     * caller must copy_from_user into *nl before calling this. */
    want = *nl;
    if (want.rlim_cur > want.rlim_max)
        return RLIMIT_ERR_INVAL;

    spin_lock_irqsave(&t->rlimit_lock, &flags);
    if (want.rlim_max > t->rlimits[resource].rlim_max && !caller_privileged) {
        /* Raising the hard limit needs SeIncreaseQuotaPrivilege; lowering it (or
         * moving the soft limit within the hard cap) is always self-permitted. */
        rc = RLIMIT_ERR_PERM;
    } else {
        t->rlimits[resource] = want;
    }
    spin_unlock_irqrestore(&t->rlimit_lock, flags);
    return rc;
}

/* Every task-level kernel stack is TASK_KSTACK_PAGES usable pages from
 * kstack_alloc(): direct-map address, guard page below, coherent on every CPU
 * before use (kstack.h). One label, so every task stack overflow reads alike. */
#define TASK_KSTACK_PAGES (TASK_STACK_SIZE / 4096u)
_Static_assert(TASK_STACK_SIZE % 4096u == 0, "TASK_STACK_SIZE must be whole pages");

static uint8_t *task_kstack_alloc(void)
{
    return (uint8_t *)kstack_alloc(TASK_KSTACK_PAGES, "GUARD: kernel task stack overflow");
}

static void task_free_kernel_stack(uint8_t *stack_base);

/* arm_capture: when non-zero (KERNEL_TESTS builds only -- release callers
 * always pass 0 via task_create()), the new task's source-level output
 * capture is armed as this function's OWN owner (active=1,
 * owner_pid=self) BEFORE the task is published (num_tasks++ below), so a
 * task selected by the scheduler on another CPU the instant it becomes
 * runnable can never observe capture_active still unset. task_create()
 * and task_create_captured() are thin wrappers over this. */
/* test_path / expect_digest are the KERNEL_TESTS loader inputs armed into
 * the new slot before publication; both are NULL for every non-launcher
 * caller and ignored entirely in the release flavor. */
struct task_nt_create_opts {
    uint32_t               inherit_handles;
    PROCESS_OBJECT        *prealloc_po;
    struct syscall_filter *inherited_filter;
};

static spinlock_t g_task_slot_lock = SPINLOCK_INIT;
static uint8_t    s_task_slot_reserved[TASK_MAX];
static uint64_t   g_task_pub_gen = 0ULL;

uint64_t task_publish_gen(void)
{
    return __atomic_load_n(&g_task_pub_gen, __ATOMIC_ACQUIRE);
}

void task_create_txn_arm_nt(int32_t caller_handle, void *caller_po, void *inherited_filter)
{
    struct thread *cthr = thread_current();
    if (!cthr)
        return;
    cthr->create_txn.slot               = 0u;
    cthr->create_txn.caller_handle      = caller_handle;
    cthr->create_txn.caller_po          = caller_po;
    cthr->create_txn.kstack             = (uint8_t *)0;
    cthr->create_txn.token              = (void *)0;
    cthr->create_txn.filter             = inherited_filter;
    cthr->create_txn.cr3                = 0;
    cthr->create_txn.job_joined         = 0u;
    cthr->create_txn.quota_inited       = 0u;
    cthr->create_txn.unveil_inited      = 0u;
    cthr->create_txn.ht_inited          = 0u;
    cthr->create_txn.ob_proc_registered = 0u;
    cthr->create_txn.ob_thr_registered  = 0u;
    cthr->create_txn.filter_attached    = 0u;
    __atomic_store_n(&cthr->create_txn.active, 1u, __ATOMIC_RELEASE);
}

/* Exclusively reserve an unpublished task slot across all task/fork
 * constructors AND bind thr->create_txn.active = 1 under g_task_slot_lock so
 * no preemption window exists between reserving a slot and owning its txn.
 * Preserves pre-armed NT caller handle/po/filter when active was set by
 * task_create_txn_arm_nt(). */
static int task_reserve_slot(void *init_token, void *init_filter)
{
    struct thread *cthr = thread_current();
    uint64_t rflags;
    uint32_t pid;

    spin_lock_irqsave(&g_task_slot_lock, &rflags);
    for (pid = 1u; pid < TASK_MAX; pid++) {
        if (!s_task_slot_reserved[pid] &&
            !__atomic_load_n(&tasks[pid].published, __ATOMIC_ACQUIRE)) {
            s_task_slot_reserved[pid] = 1u;
            if (cthr) {
                uint8_t pre_armed = __atomic_load_n(&cthr->create_txn.active, __ATOMIC_ACQUIRE);
                if (!pre_armed) {
                    cthr->create_txn.caller_handle = INVALID_HANDLE_VALUE;
                    cthr->create_txn.caller_po     = (void *)0;
                    cthr->create_txn.filter        = init_filter;
                } else if (init_filter) {
                    cthr->create_txn.filter        = init_filter;
                }
                cthr->create_txn.slot               = pid;
                cthr->create_txn.kstack             = (uint8_t *)0;
                cthr->create_txn.token              = init_token;
                cthr->create_txn.cr3                = 0;
                cthr->create_txn.job_joined         = 0u;
                cthr->create_txn.quota_inited       = 0u;
                cthr->create_txn.unveil_inited      = 0u;
                cthr->create_txn.ht_inited          = 0u;
                cthr->create_txn.ob_proc_registered = 0u;
                cthr->create_txn.ob_thr_registered  = 0u;
                cthr->create_txn.filter_attached    = 0u;
                __atomic_store_n(&cthr->create_txn.active, 1u, __ATOMIC_RELEASE);
            }
            spin_unlock_irqrestore(&g_task_slot_lock, rflags);
            return (int)pid;
        }
    }
    spin_unlock_irqrestore(&g_task_slot_lock, rflags);
    return -1;
}

static void task_release_reserved_slot(uint32_t pid)
{
    uint64_t rflags;
    if (pid == 0u || pid >= TASK_MAX)
        return;
    spin_lock_irqsave(&g_task_slot_lock, &rflags);
    s_task_slot_reserved[pid] = 0u;
    spin_unlock_irqrestore(&g_task_slot_lock, rflags);
}

#ifdef KERNEL_TESTS
void task_test_reclaim_tail_slot(uint32_t pid)
{
    uint64_t rflags;

    if (pid == 0u || pid >= TASK_MAX)
        return;
    spin_lock_irqsave(&g_task_slot_lock, &rflags);
    if (pid + 1u == num_tasks &&
        !s_task_slot_reserved[pid] &&
        tasks[pid].state == TASK_DEAD &&
        tasks[pid].cleaned_up &&
        !tasks[pid].ob_process_obj) {
        __atomic_store_n(&tasks[pid].published, 0u, __ATOMIC_RELEASE);
        memset(&tasks[pid], 0, sizeof(tasks[pid]));
        num_tasks = pid;
        __atomic_fetch_add(&g_task_pub_gen, 1u, __ATOMIC_ACQ_REL);
    }
    spin_unlock_irqrestore(&g_task_slot_lock, rflags);
}
#endif

void task_abort_create_txn(struct thread *thr)
{
    uint64_t abort_irq;
    uint32_t pid;
    int32_t caller_handle;
    void *caller_po;
    uint8_t *kstack;
    void *tok, *flt;
    uintptr_t cr3;
    uint8_t job_joined, quota_inited, unveil_inited, ht_inited;
    uint8_t ob_proc_reg, ob_thr_reg, flt_attached;

    if (!thr)
        return;

    /* Mask local interrupts across the entire unwind so a timer preemption
     * cannot abandon a half-unwound reservation; active stays set until every
     * acquired resource and the reserved slot bit are released. */
    abort_irq = local_irq_save();
    if (__atomic_load_n(&thr->create_txn.active, __ATOMIC_ACQUIRE) == 0u) {
        local_irq_restore(abort_irq);
        return;
    }

    pid           = thr->create_txn.slot;
    caller_handle = thr->create_txn.caller_handle;
    caller_po     = thr->create_txn.caller_po;
    kstack        = thr->create_txn.kstack;
    tok           = thr->create_txn.token;
    flt           = thr->create_txn.filter;
    cr3           = thr->create_txn.cr3;
    job_joined    = thr->create_txn.job_joined;
    quota_inited  = thr->create_txn.quota_inited;
    unveil_inited = thr->create_txn.unveil_inited;
    ht_inited     = thr->create_txn.ht_inited;
    ob_proc_reg   = thr->create_txn.ob_proc_registered;
    ob_thr_reg    = thr->create_txn.ob_thr_registered;
    flt_attached  = thr->create_txn.filter_attached;

    thr->create_txn.slot               = 0u;
    thr->create_txn.caller_handle      = INVALID_HANDLE_VALUE;
    thr->create_txn.caller_po          = (void *)0;
    thr->create_txn.kstack             = (uint8_t *)0;
    thr->create_txn.token              = (void *)0;
    thr->create_txn.filter             = (void *)0;
    thr->create_txn.cr3                = 0;
    thr->create_txn.job_joined         = 0u;
    thr->create_txn.quota_inited       = 0u;
    thr->create_txn.unveil_inited      = 0u;
    thr->create_txn.ht_inited          = 0u;
    thr->create_txn.ob_proc_registered = 0u;
    thr->create_txn.ob_thr_registered  = 0u;
    thr->create_txn.filter_attached    = 0u;

    if (pid != 0u && pid < TASK_MAX) {
        thread_free_xsave(&tasks[pid].threads[0]);
        if (ob_thr_reg)
            ob_thread_mark_dead(pid, 0u);
        if (ob_proc_reg)
            ob_process_abort_unpublished(&tasks[pid]);
        if (flt_attached) {
            syscall_filter_task_teardown(&tasks[pid]);
            flt = (void *)0;
        }
        if (cr3) {
            vmm_destroy_user_pml4(cr3);
            tasks[pid].cr3 = 0;
        }
        if (ht_inited)
            ob_handle_table_destroy(&tasks[pid].handle_table);
        if (unveil_inited)
            pledge_unveil_teardown(&tasks[pid]);
        if (kstack)
            task_free_kernel_stack(kstack);
        if (quota_inited)
            quota_task_teardown(&tasks[pid]);
        if (job_joined)
            ob_job_detach_task(&tasks[pid]);
        if (tok)
            PsDereferencePrimaryToken((ACCESS_TOKEN *)tok);
        task_release_reserved_slot(pid);
    }

    if (flt)
        kfree(flt);
    if (caller_handle != INVALID_HANDLE_VALUE && thr->parent_task < TASK_MAX)
        ObpCancelReservedHandle(&tasks[thr->parent_task].handle_table, caller_handle);
    if (caller_po)
        ObDereferenceObject(caller_po);

    __atomic_store_n(&thr->create_txn.active, 0u, __ATOMIC_RELEASE);
    local_irq_restore(abort_irq);
}

static void task_publish_slot(uint32_t pid, uint32_t parent_pid_for_pgid)
{
    struct thread *cur_thr = thread_current();
    int32_t commit_h = INVALID_HANDLE_VALUE;
    void *drop_po = (void *)0;
    uint32_t caller_pid = TASK_MAX;
    uint64_t pub_irq, sf, jf;

    /* Mask local IRQs across publication, reserved-handle commit, and creation
     * ref drop so cancellation can never orphan caller_po or expose a live
     * handle before published == 1. */
    pub_irq = local_irq_save();
    spin_lock_irqsave(&g_task_slot_lock, &sf);
    if (cur_thr) {
        commit_h = cur_thr->create_txn.caller_handle;
        drop_po = cur_thr->create_txn.caller_po;
        caller_pid = cur_thr->parent_task;
        cur_thr->create_txn.caller_po = (void *)0;
        cur_thr->create_txn.caller_handle = INVALID_HANDLE_VALUE;
        cur_thr->create_txn.filter = (void *)0;
        __atomic_store_n(&cur_thr->create_txn.active, 0u, __ATOMIC_RELEASE);
    }
    jf = pgroup_jobctl_lock();
    tasks[pid].pgid = tasks[parent_pid_for_pgid].pgid;
    tasks[pid].sid  = tasks[parent_pid_for_pgid].sid;
    tasks[pid].has_execed = 0;
    __atomic_store_n(&tasks[pid].published, 1u, __ATOMIC_RELEASE);
    s_task_slot_reserved[pid] = 0u;
    if (pid + 1u > num_tasks)
        num_tasks = pid + 1u;
    __atomic_fetch_add(&g_task_pub_gen, 1ULL, __ATOMIC_RELEASE);
    pgroup_jobctl_unlock(jf);
    spin_unlock_irqrestore(&g_task_slot_lock, sf);
    if (commit_h != INVALID_HANDLE_VALUE && drop_po && caller_pid < TASK_MAX)
        ObpCommitReservedHandle(&tasks[caller_pid].handle_table,
                                commit_h, drop_po, 0);
    if (drop_po)
        ObDereferenceObject(drop_po);
    local_irq_restore(pub_irq);
}

static int task_create_internal(task_entry_t entry, const char *name,
                                int arm_capture,
                                const char *test_path,
                                const uint8_t *expect_digest,
                                const struct task_nt_create_opts *nt_opts)
{
    int slot;
    uint32_t pid;
    uint8_t *stack;
    uint64_t *sp;
    ACCESS_TOKEN *inherited_token = (ACCESS_TOKEN *)0;

    /* Inherit the creating task's primary token and reserve the slot with
     * local IRQs masked so token ownership transfers directly into create_txn. */
    {
        uint64_t step_irq = local_irq_save();
        int tok_rc = task_inherit_primary_token(current_task, &inherited_token);
        if (tok_rc < 0) {
            local_irq_restore(step_irq);
            klog(LOG_ERROR, "sched",
                 "task_create: primary-token inheritance failed; failing closed");
            task_abort_create_txn(thread_current());
            return -1;
        }
        slot = task_reserve_slot(inherited_token,
                                 nt_opts ? (void *)nt_opts->inherited_filter : (void *)0);
        if (slot < 0) {
            if (inherited_token)
                PsDereferencePrimaryToken(inherited_token);
            local_irq_restore(step_irq);
            klog(LOG_ERROR, "sched", "task_create: max tasks reached");
            task_abort_create_txn(thread_current());
            return -1;
        }
        local_irq_restore(step_irq);
    }
    pid = (uint32_t)slot;

    /* Job Object inheritance BEFORE any further allocation, so a creator whose
     * job is terminated or at its active-process limit fails process creation
     * CLOSED with only the token to unwind. Without this, a job member could
     * spawn a child outside the job via NtCreateProcess, escaping active-process
     * limits and job-wide termination. Set the fields ob_job_assign reads (pid,
     * state, job) FIRST -- a reused slot still holds a prior tenant's stale
     * state (possibly TASK_DEAD, which would wrongly reject) and job pointer.
     * The TCB init block re-sets pid/state idempotently and no longer clears
     * job (this call owns it). */
    tasks[pid].pid = pid;
    tasks[pid].state = TASK_READY;
    tasks[pid].job = NULL;
    tasks[pid].job_absorb.active = 0;
    tasks[pid].job_lock.flag = 0;    /* unlocked; guards t->job for assign/detach */
    event_init(&tasks[pid].exit_event, "task_exit", EVENT_MANUAL_RESET, 0);
    tasks[pid].ob_process_obj = NULL;
    tasks[pid].nt_auto_reap   = 0;
    tasks[pid].cleaned_up     = 0;
    /* Stale-slot reset of the quota fields MUST precede ob_job_fork_inherit:
     * joining a job now reads task->quota under task->quota_lock (the job
     * absorbs the joiner's usage), so a reused slot would hand that read a
     * prior tenant's freed block pointer and a possibly-still-locked lock word.
     * Same reason job/job_absorb are reset just above. */
    tasks[pid].quota = NULL;
    tasks[pid].quota_user = NULL;
    tasks[pid].quota_lock.flag = 0;
    /* Re-open the charge gate and drop the stale ledger POINTER. Both are
     * load-bearing on a reused slot, in opposite directions: the previous tenant
     * left the gate SEALED at its death, so a slot that inherited it would refuse
     * every charge this new process ever makes; and the ledger pointer was
     * cleared at that tenant's reap, but clearing it again here is what keeps the
     * invariant true for any path that reaches a slot without a reap (the pointer
     * is not ours to release -- the reap already dropped the task's reference,
     * and any surviving obligation holds its own). */
    atomic64_set(&tasks[pid].quota_gate, QUOTA_GATE_PACK(QUOTA_GATE_OPEN, 0));
    tasks[pid].quota_ledger = NULL;
    tasks[pid].quota_policy_lock.flag = 0;   /* same reason: never inherit a held lock word */
    /* Windows quota limits are per-process and NOT inherited (Windows seeds a
     * new process from the system defaults). Reset rather than copy, so a
     * recycled slot cannot present the dead tenant's working-set caps. */
    quota_policy_reset(&tasks[pid]);
    {
        uint64_t step_irq = local_irq_save();
        int jrc = ob_job_fork_inherit(&tasks[pid], &tasks[current_task]);
        if (jrc == 0 && thread_current())
            thread_current()->create_txn.job_joined = 1u;
        local_irq_restore(step_irq);
        if (jrc != 0) {
            klog(LOG_ERROR, "sched",
                 "task_create: job inheritance rejected (terminated/at-limit); failing closed");
            task_abort_create_txn(thread_current());
            return -1;
        }
    }
    /* Fail closed -- an unaccounted process is an unenforced limit. */
    {
        uint64_t step_irq = local_irq_save();
        NTSTATUS qst = quota_task_init(&tasks[pid], inherited_token);
        if (qst == STATUS_SUCCESS && thread_current())
            thread_current()->create_txn.quota_inited = 1u;
        local_irq_restore(step_irq);
        if (qst != STATUS_SUCCESS) {
            klog(LOG_ERROR, "sched", "task_create: quota block allocation failed");
            task_abort_create_txn(thread_current());
            return -1;
        }
    }

    /* Guarded kernel stack at its direct-map address (kstack.h). Refuse
     * rather than run a task on an unguarded stack: a silent overflow corrupts
     * whatever sits below it, while a refused task_create is visible. */
    {
        uint64_t step_irq = local_irq_save();
        stack = task_kstack_alloc();
        if (stack && thread_current())
            thread_current()->create_txn.kstack = stack;
        local_irq_restore(step_irq);
        if (!stack) {
            klog(LOG_ERROR, "sched", "task_create: cannot allocate a guarded kernel stack");
            task_abort_create_txn(thread_current());
            return -1;
        }
    }

    /* Set up initial stack as a full interrupt frame so the ISR stub can
     * iretq into task_wrapper on the first preemptive switch.
     *
     * The ISR restore sequence is:
     *   pop r15..r8  (8 regs)
     *   pop rbp rdi rsi rdx rcx rbx rax  (7 regs)
     *   add rsp, 16  (skip int_no, err_code)
     *   iretq        (pops rip, cs, rflags, rsp, ss)
     *
     * Total: 22 qwords on the stack.
     */
    sp = (uint64_t *)(stack + TASK_STACK_SIZE);

    /* Align to 16 bytes */
    sp = (uint64_t *)((uint64_t)sp & ~0xFULL);

    /* Reserve space for a secondary stack area that iretq will set RSP to.
     * iretq pops RIP, CS, RFLAGS, RSP, SS -- the RSP in the frame tells
     * the CPU where to set the stack AFTER returning. */
    {
        uint64_t new_rsp = (uint64_t)sp;  /* stack top after iretq */

        sp -= 22;
        sp[0]  = 0;                           /* r15 */
        sp[1]  = 0;                           /* r14 */
        sp[2]  = 0;                           /* r13 */
        sp[3]  = (uint64_t)entry;             /* r12 = entry function ptr */
        sp[4]  = 0;                           /* r11 */
        sp[5]  = 0;                           /* r10 */
        sp[6]  = 0;                           /* r9 */
        sp[7]  = 0;                           /* r8 */
        sp[8]  = 0;                           /* rbp */
        sp[9]  = 0;                           /* rdi */
        sp[10] = 0;                           /* rsi */
        sp[11] = 0;                           /* rdx */
        sp[12] = 0;                           /* rcx */
        sp[13] = 0;                           /* rbx */
        sp[14] = 0;                           /* rax */
        sp[15] = 0;                           /* int_no (dummy) */
        sp[16] = 0;                           /* err_code (dummy) */
        sp[17] = (uint64_t)task_wrapper;      /* rip */
        sp[18] = GDT_KERNEL_CODE;             /* cs = 0x08 */
        sp[19] = 0x202;                       /* rflags: IF set */
        sp[20] = new_rsp;                     /* rsp after iretq */
        sp[21] = GDT_KERNEL_DATA;             /* ss = 0x10 */
    }

    /* Initialize TCB */
    tasks[pid].pid = pid;
    tasks[pid].state = TASK_READY;
    tasks[pid].rsp = (uint64_t)sp;
    tasks[pid].stack_base = stack;
    tasks[pid].kernel_rsp = (uint64_t)(stack + TASK_STACK_SIZE);
    tasks[pid].threads[0].kernel_rsp = tasks[pid].kernel_rsp;
    tasks[pid].user_stack_base = (uint8_t *)0;  /* kernel task */
    tasks[pid].name = name;
    task_set_cwd(&tasks[pid], "C:\\");   /* kernel threads default to the boot drive root */
    tasks[pid].parent_pid = current_task;
    /* pgid/sid/has_execed are inherited + published atomically under the
     * job-control lock at num_tasks++ (see below), so the child can never appear
     * in a process group mid-setsid. */
    tasks[pid].exit_status = 0;
    tasks[pid].wait_pid = -1;
    tasks[pid].exec_pending = 0;
    /* A recycled slot must never inherit the previous occupant's parked exec
     * stack -- that pointer was already freed by its task_cleanup, so keeping
     * it would double-free on this task's first exec. */
    tasks[pid].stack_pending_free = (uint8_t *)0;
    /* Harness self-report is per-process and never inherited: a recycled
     * slot presenting the previous tenant's submission would make this
     * task's own UTEST_END read as the forbidden second call. */
    TASK_UTEST_REPORT_RESET(&tasks[pid]);
    task_init_accounting(&tasks[pid]);
    task_rlimit_inherit(&tasks[pid], &tasks[current_task]); /* inherit creator's limits */
    tasks[pid].cr3 = 0;  /* kernel task uses boot PML4 */
    tasks[pid].syscall_filter = (struct syscall_filter *)0;  /* no filter; clear stale tenant ptr on slot reuse */
    tasks[pid].syscall_filter_counted = 0;
    tasks[pid].mitigation_flags = 0;  /* fresh: no mitigation policy; clear stale bits on slot reuse */
    tasks[pid].search_path_mode = 0;  /* unset -> default safe SearchPathW ordering; clear stale bits on slot reuse */
    tasks[pid].pledge_mask = 0;       /* not pledged; clear stale bits on slot reuse */
    fault_site_reset_task(&tasks[pid]);  /* no stale fault-site arm on slot reuse */
    tasks[pid].unveil_list = (struct unveil_entry *)0;  /* full FS visible; clear stale tenant list ptr */
    tasks[pid].unveil_locked = 0;
    tasks[pid].unveil_active = 0;
    tasks[pid].unveil_gen = 0;
    /* tasks[pid].job is set by the early ob_job_fork_inherit above (creator's
     * job or NULL) -- do NOT clear it here or the inheritance would be lost. */
    tasks[pid].threads[0].pledge_pending = 0;

    /* Thread 0 = main thread (uses task's kernel stack) */
    tasks[pid].threads[0].id = 0;
    /* Keep entryless processes (e.g. NtCreateProcess before exec) non-runnable
     * until an executable entry point is installed. */
    if (!entry) {
        tasks[pid].threads[0].state = THREAD_BLOCKED;
        tasks[pid].threads[0].suspend_count = 1;
    } else {
        tasks[pid].threads[0].state = THREAD_READY;
        tasks[pid].threads[0].suspend_count = 0;
    }
    tasks[pid].threads[0].suspended_while_blocked = 0;
    tasks[pid].threads[0].stack_base = (uint8_t *)0;  /* shares task stack */
    tasks[pid].threads[0].stack_size = 0;
    tasks[pid].threads[0].parent_task = pid;
    tasks[pid].threads[0].join_tid = -1;
    tasks[pid].threads[0].event_blocked_on = (struct event *)0;
    tasks[pid].threads[0].priority        = sched_prio_to_nt((uint8_t)SCHED_PRIO_KERNEL);
    tasks[pid].threads[0].base_priority   = tasks[pid].threads[0].priority;
    tasks[pid].threads[0].sched_prio      = (uint8_t)SCHED_PRIO_KERNEL;
    tasks[pid].threads[0].sched_base_prio = (uint8_t)SCHED_PRIO_KERNEL;
    memset(tasks[pid].threads[0].sched_pi_counts, 0,
           sizeof(tasks[pid].threads[0].sched_pi_counts));
    tasks[pid].threads[0].rq_queued = 0;
    tasks[pid].threads[0].rq_prio   = 0;
    tasks[pid].threads[0].rq_cpu    = 0;
    tasks[pid].threads[0].rq_owner  = (run_queue_t *)0;
    tasks[pid].threads[0].rq_next   = (struct thread *)0;
    tasks[pid].threads[0].rq_prev   = (struct thread *)0;
    tasks[pid].threads[0].wait_subs_lock.flag = 0;
    tasks[pid].threads[0].previous_mode = 0;  /* KernelMode on slot reuse */
    fault_site_reset_thread(&tasks[pid].threads[0]);  /* no stale site marker */
    tasks[pid].threads[0].in_system_service = 0;  /* no syscall in flight on a reused slot */
#ifdef KERNEL_TESTS
    thread_utest_cap_reset(&tasks[pid].threads[0]);  /* no open capture write on a reused slot */
#endif
    tasks[pid].threads[0].impersonation_token = (void *)0;  /* no stale impersonation on slot reuse */
    tasks[pid].threads[0].kernel_exception_list = (struct ki_exception_registration *)0;  /* no stale KI_TRY chain */
    thread_free_xsave(&tasks[pid].threads[0]);  /* clean FPU/PKRU state on fresh or reused slot */
    tasks[pid].threads[0].root_override = 0;
    tasks[pid].threads[0].teb = (void *)0;
    tasks[pid].threads[0].kernel_gs_base = 0;
    /* Reset the main thread's APC state (sets apc_state.process; matches the
     * secondary-thread create paths). Fresh task slot, but keep the contract
     * uniform: every THREAD_READY thread-0 has initialized APC state. */
    {
        uint64_t af;
        spin_lock_irqsave(&tasks[pid].threads[0].apc_lock, &af);
        apc_thread_init(&tasks[pid].threads[0].apc_state, &tasks[pid]);
        tasks[pid].threads[0].kernel_apc_disable  = 0;
        tasks[pid].threads[0].special_apc_disable = 0;
        spin_unlock_irqrestore(&tasks[pid].threads[0].apc_lock, af);
    }
    tasks[pid].num_threads = 1;
    mutex_init(&tasks[pid].thread_lock, "threads");
    /* Primary token slot: explicit assignment doubles as the stale-slot reset
     * (a prior tenant's pointer must never survive a reused slot). Set before
     * num_tasks++ so the task is never published token-less; the slot owns the
     * dup's reference (NULL only pre-SRM-init, tolerated for KernelMode). */
    tasks[pid].token = inherited_token;
    signal_init_task(&tasks[pid].signals);
    {
        uint64_t step_irq = local_irq_save();
        int htrc = ob_handle_table_init(&tasks[pid].handle_table);
        if (htrc == 0 && thread_current())
            thread_current()->create_txn.ht_inited = 1u;
        local_irq_restore(step_irq);
        if (htrc != 0) {
            task_abort_create_txn(thread_current());
            return -1;
        }
    }
    /* Every constructor resets the capture fields, matching
     * TASK_UTEST_REPORT_RESET's pattern, then arms them for THIS task
     * (owner=self) when requested -- both BEFORE num_tasks++ publishes
     * the task, for the same reason the token assignment above runs
     * first: nothing may observe a half-initialized slot. task_exec()
     * does NOT reset these (unlike utest_report): capture ownership is
     * per-process-lifetime, not per-loaded-image, so it survives the
     * kernel-task-to-ring-3 self-transition this loader performs. */
    TASK_UTEST_CAPTURE_RESET(&tasks[pid]);
    /* Loader evidence: reset here with the rest, then armed with THIS
     * invocation's inputs below -- both before num_tasks++, for the same
     * reason the capture arming is. */
    TASK_UTEST_LOADER_RESET(&tasks[pid]);
#ifdef KERNEL_TESTS
    if (arm_capture) {
        tasks[pid].utest_capture_active = 1;
        tasks[pid].utest_capture_owner_pid = pid;
        /* The loader reads these once it is scheduled in; publishing them
         * here rather than after the spawn call returns is what binds them
         * to THIS child.
         *
         * Be precise about what that ordering rests on, because the whole
         * point of this record is to stop crediting guarantees nothing
         * provides. It is NOT a C memory-model edge: num_tasks is a plain
         * global the scheduler reads without an acquire, so placement
         * before the increment orders nothing by itself. It is the
         * single-dispatch invariant -- one global current_task, APs park
         * in ap_entry() without ever calling schedule(). That invariant is
         * CHECKED, not asserted: task_utest_note_frame_adopted() reports
         * once if a frame is ever adopted off the BSP, and the loader
         * reports once if it starts on one. Neither is a barrier and
         * neither runs on the ordinary switch path; they turn a silent
         * wrong answer into a loud one. The release/acquire publication
         * protocol that would make this ordering real belongs to the
         * per-CPU run-queue work in 03-memory-concurrency/TODO-07. */
        tasks[pid].utest_loader.test_path     = test_path;
        tasks[pid].utest_loader.expect_digest = expect_digest;
        /* The owner-to-name binding MUST reach the wire before num_tasks++
         * below makes this task schedulable -- an already-published task
         * selected by another CPU could otherwise emit a capture chunk
         * record before a downstream consumer has any binding for its
         * owner pid. */
        test_usermode_capture_begin(pid, name);
    }
#else
    (void)arm_capture;
    /* Same reason as arm_capture above: the loader inputs stay in the
     * signature for BOTH flavors so the wrapper contract does not change,
     * but nothing consumes them when the record does not exist. -Werror
     * -Wunused-parameter turns the omission into a release-build failure
     * that the default KERNEL_TESTS=on build cannot see. */
    (void)test_path;
    (void)expect_digest;
#endif
    /* For NtCreateProcess, perform all fallible child setup privately BEFORE
     * task_publish_slot() makes the PID visible, so a failure never exposes or
     * leaks a task slot and never redirects an interleaved open. */
    if (nt_opts) {
        {
            uint64_t step_irq = local_irq_save();
            int urc = pledge_unveil_inherit(&tasks[pid], &tasks[current_task]);
            if (urc == 0 && thread_current())
                thread_current()->create_txn.unveil_inited = 1u;
            local_irq_restore(step_irq);
            if (urc != 0) {
                task_abort_create_txn(thread_current());
                return -1;
            }
        }
        if (nt_opts->inherit_handles &&
            ob_handle_table_inherit_strict(&tasks[current_task].handle_table,
                                           &tasks[pid].handle_table) < 0) {
            task_abort_create_txn(thread_current());
            return -1;
        }
        if (nt_opts->inherited_filter) {
            uint64_t step_irq = local_irq_save();
            syscall_filter_attach(&tasks[pid], nt_opts->inherited_filter);
            if (thread_current()) {
                thread_current()->create_txn.filter_attached = 1u;
                thread_current()->create_txn.filter = (void *)0;
            }
            local_irq_restore(step_irq);
        }
        tasks[pid].nt_auto_reap = 1;
        if (nt_opts->prealloc_po) {
            uint64_t step_irq = local_irq_save();
            ob_process_attach(&tasks[pid], nt_opts->prealloc_po);
            if (thread_current())
                thread_current()->create_txn.ob_proc_registered = 1u;
            local_irq_restore(step_irq);
        }
    } else {
        /* Bind canonical PROCESS_OBJECT BEFORE publication so an intervening
         * NtOpenProcess can never install a competing fallback object. */
        uint64_t step_irq = local_irq_save();
        ob_process_create(&tasks[pid]);
        if (thread_current())
            thread_current()->create_txn.ob_proc_registered = 1u;
        local_irq_restore(step_irq);
    }
    {
        uint64_t step_irq = local_irq_save();
        ob_thread_create(&tasks[pid].threads[0], pid);
        if (thread_current())
            thread_current()->create_txn.ob_thr_registered = 1u;
        local_irq_restore(step_irq);
    }

    /* Publish the completed slot atomically under slot + job-control locks. */
    task_publish_slot(pid, current_task);

    /* Enqueue main thread on the O(1) priority run queue now that the slot is
     * fully published, unless created without an entry point or suspended. */
    if (entry && tasks[pid].threads[0].state == THREAD_READY)
        sched_enqueue_thread(&tasks[pid].threads[0]);

    klog(LOG_DEBUG, "sched", "Task %u (\"%s\") created (kernel)",
           (uint64_t)pid, name ? name : "?");

    return (int)pid;
}

int task_create(task_entry_t entry, const char *name)
{
    return task_create_internal(entry, name, 0,
                                (const char *)0, (const uint8_t *)0,
                                (const struct task_nt_create_opts *)0);
}

int task_create_nt_process(const char *name, uint32_t inherit_handles,
                           void *prealloc_po,
                           struct syscall_filter *inherited_filter)
{
    struct task_nt_create_opts opts;
    opts.inherit_handles  = inherit_handles;
    opts.prealloc_po      = (PROCESS_OBJECT *)prealloc_po;
    opts.inherited_filter = inherited_filter;
    return task_create_internal((task_entry_t)0, name, 0,
                                (const char *)0, (const uint8_t *)0,
                                &opts);
}

int task_create_suspended(task_entry_t entry, const char *name)
{
    int pid;
    uint64_t flags;

    if (!entry)
        return -1;
    /* Create without enqueueing by passing NULL entry temporarily would skip
     * the frame; instead disable preemption around create + immediate suspend
     * before any tick can dispatch it. */
    flags = local_irq_save();
    pid = task_create_internal(entry, name, 0,
                               (const char *)0, (const uint8_t *)0,
                               (const struct task_nt_create_opts *)0);
    if (pid >= 0) {
        struct thread *thr = &tasks[pid].threads[0];
        thr->suspend_count = 1;
        thr->suspended_while_blocked = 0;
        __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        sched_dequeue_if_queued(thr);
    }
    local_irq_restore(flags);
    return pid;
}

void task_resume_initial(uint32_t pid)
{
    struct task *t = task_get_by_pid(pid);
    struct thread *thr;
    uint64_t af;
    int need_enq = 0;

    if (!t || t->state == TASK_DEAD)
        return;
    thr = &t->threads[0];
    spin_lock_irqsave(&thr->apc_lock, &af);
    if (thr->suspend_count > 0) {
        thr->suspend_count--;
        if (thr->suspend_count == 0 && thr->state == THREAD_BLOCKED &&
            !thr->suspended_while_blocked) {
            thr->state = THREAD_READY;
            need_enq = 1;
        }
    }
    spin_unlock_irqrestore(&thr->apc_lock, af);
    if (need_enq)
        sched_enqueue_thread(thr);
}

#ifdef KERNEL_TESTS
int task_create_captured(task_entry_t entry, const char *name,
                         const char *test_path,
                         const uint8_t *expect_digest)
{
    return task_create_internal(entry, name, 1, test_path, expect_digest,
                                (const struct task_nt_create_opts *)0);
}
#endif

/* Cooperative yield via software interrupt.
 * Triggers INT 0x81 which goes through the ISR stub (saves full frame),
 * then yield_irq_handler forces a context switch via schedule_now(). */
void yield(void)
{
    /* Giving the CPU away at DISPATCH_LEVEL breaks the level's promise that no
     * other thread runs: reported here, where the caller is known. */
    ASSERT_IRQL_PASSIVE_OR_APC();
    __asm__ volatile("int $0x81");
}

/* --- Yield interrupt handler (INT 0x81) ---
 * Forces an immediate context switch (ignores quantum). */
static uint64_t yield_irq_handler(struct interrupt_frame *frame)
{
    return schedule_now(frame);
}

/* IBPB on a cross-process switch involving a user-capable task (TODO-10 S8).
 * Flushes the indirect branch predictor so one process cannot leave branches the
 * next mis-speculates. STRUCTURAL user-capable test (own cr3 != kernel PML4 /
 * user stack), NOT "NULL token == user" -- kernel tasks (cr3=0, NULL token) must
 * not IBPB on every kthread switch. Same-task (same process) thread switches and
 * pure kernel-task->kernel-task switches take no IBPB. No-op without CPU_FEATURE_IBPB. */
static void sched_cross_domain_ibpb(uint32_t prev_task, uint32_t next_task)
{
    if (prev_task == next_task)
        return;
    int prev_user = tasks[prev_task].cr3 != 0 ||
                    tasks[prev_task].user_stack_base != NULL;
    int next_user = tasks[next_task].cr3 != 0 ||
                    tasks[next_task].user_stack_base != NULL;
    if (prev_user || next_user)
        cpu_issue_ibpb();
}

/* Force an immediate context switch (called from yield INT or schedule). */
uint64_t schedule_now(struct interrupt_frame *frame)
{
    uint32_t prev_task, prev_thread;
    uint32_t next_task, next_thread;
    struct thread *prev_thr, *next_thr;

    prev_task = current_task;
    prev_thread = current_thread;
    prev_thr = task_thread_slot(prev_task, prev_thread);

    if (num_tasks <= 1 && tasks[0].num_threads <= 1 &&
        prev_thread != SCHED_IDLE_TID &&
        (tasks[0].state == TASK_RUNNING || tasks[0].state == TASK_READY) &&
        (prev_thr->state == THREAD_RUNNING || prev_thr->state == THREAD_READY))
        return (uint64_t)frame;

    next_thr = sched_pick_next_thread(&tasks[prev_task], prev_thr);
    next_task = next_thr ? next_thr->parent_task : prev_task;
    next_thread = next_thr ? next_thr->id : prev_thread;

    if (next_task == prev_task && next_thread == prev_thread) {
        if (prev_thread != SCHED_IDLE_TID) {
            if (tasks[prev_task].state == TASK_READY)
                tasks[prev_task].state = TASK_RUNNING;
        }
        if (prev_thr->state == THREAD_READY)
            prev_thr->state = THREAD_RUNNING;
        return (uint64_t)frame;
    }

    irql_switch_release_tpr(frame->irql);

    /* Voluntary switch (process accounting): prev_task reached schedule_now() via
     * an explicit yield()/block, not a tick preempt -- so this is a voluntary
     * context switch out. */
    __atomic_fetch_add(&tasks[prev_task].vol_ctxsw, 1ull, __ATOMIC_RELAXED);

    /* FPU/SIMD + PKRU save for cooperative path (sample local CR4.PKE once). */
    int switch_pku_on = fpu_pku_active();
    fpu_save_thread(prev_thr, switch_pku_on);

    /* Save current task/thread's interrupt frame pointer
     * (skip if exec_pending -- don't overwrite the exec'd frame).
     *
     * ACQUIRE, to actually implement the pairing task_exec's publication
     * documents. This is the gate that protects tasks[prev_task].rsp, and
     * observing a stale zero here is the worst outcome in the protocol: the
     * pre-exec syscall frame overwrites the freshly published exec frame and the
     * task resumes at its old RIP over an image that no longer exists -- the
     * exact failure that survived 297 commits. The GS gate further down was
     * already atomic for the same reason; a plain read here left the more
     * damaging half of the same protocol unpaired. */
    if (prev_thread == SCHED_IDLE_TID) {
        s_idle_thread.rsp = (uint64_t)frame;
        s_idle_thread.state = THREAD_READY;
    } else {
        if (!__atomic_load_n(&tasks[prev_task].exec_pending, __ATOMIC_ACQUIRE)) {
            /* Save to thread if multi-threaded, otherwise to task */
            if (prev_thread > 0)
                tasks[prev_task].threads[prev_thread].rsp = (uint64_t)frame;
            else
                tasks[prev_task].rsp = (uint64_t)frame;
        }
        if (tasks[prev_task].state == TASK_RUNNING)
            tasks[prev_task].state = TASK_READY;
        if (prev_thr->state == THREAD_RUNNING)
            prev_thr->state = THREAD_READY;
    }

    /* Switch to next task/thread */
    if (next_thread != SCHED_IDLE_TID)
        tasks[next_task].state = TASK_RUNNING;
    next_thr->state = THREAD_RUNNING;

    /* exec_pending stuck detection: if set for too long, frame was never consumed.
     * Read ONCE and reused for the adoption evidence below: a non-zero value
     * here means this switch-in is the moment the frame task_exec published
     * gets consumed, which is the only thing the scheduler can honestly
     * witness about a task's passage into ring 3. */
    {
        /* ACQUIRE, pairing with the RELEASE store in task_exec, and
         * matching the save-gate's load earlier in this function. A plain
         * read here could observe a stale zero, clear exec_pending without
         * marking, and report a genuinely adopted frame as never-ran. */
        uint32_t adopting = __atomic_load_n(&tasks[next_task].exec_pending,
                                            __ATOMIC_ACQUIRE);

        if (adopting &&
            tasks[next_task].exec_pending_tick &&
            (uptime() - tasks[next_task].exec_pending_tick) > EXEC_PENDING_STUCK_TICKS) {
            klog(LOG_WARN, "sched", "PID %u: exec_pending stuck for %u ticks -- force-clearing",
                 (uint64_t)next_task,
                 (uint64_t)(uptime() - tasks[next_task].exec_pending_tick));
        }
        /* Marked whenever a publication is CONSUMED here, deliberately
         * without a next_thread == 0 gate.
         *
         * Such a gate is locally more precise -- the switch-in returns
         * threads[next_thread].rsp for a secondary thread and
         * tasks[next_task].rsp only for thread 0 -- but it is wrong
         * overall, because the clear below is unconditional. Gating only
         * the mark means a sibling switch-in consumes the flag while
         * skipping the mark, and the later thread-0 switch-in that really
         * does run the exec frame finds nothing left to mark: a binary
         * that RAN would then be reported as never-ran, hiding a genuine
         * failure. Erring the other way (marking a publication whose
         * frame a sibling switch-in swallowed) pushes the ambiguous case
         * toward FAIL, which is the direction u_record_verdict is
         * explicitly built to prefer.
         *
         * For the launcher's own children the two readings coincide:
         * task_create_captured makes a single-threaded task and the
         * loader execs itself, so next_thread is always 0 at this point.
         * The divergence is only reachable for a multi-threaded exec,
         * whose clear-versus-consume semantics are a scheduler design
         * question filed rather than settled here -> see
         * the per-CPU run-queue work in 03-memory-concurrency/TODO-07. */
        if (adopting)
            TASK_UTEST_NOTE_FRAME_ADOPTED(&tasks[next_task]);
    }
    /* Release-store so a future cross-CPU acquirer in the save-gate
     * above sees the zero together with every write that preceded
     * this point (rsp, state, kernel_gs_base). */
    __atomic_store_n(&tasks[next_task].exec_pending, 0u, __ATOMIC_RELEASE);
    tasks[next_task].exec_pending_tick = 0;
    current_task = next_task;
    current_thread = next_thread;
    sched_ticks = 0;

    /* Update TSS rsp0 + per-CPU syscall_rsp0 for the incoming thread's
     * kernel stack.  Per-thread, not per-task, so each thread in a
     * multi-threaded process gets its own ring-0 entry stack. */
    {
        uint64_t next_krsp = next_thr->kernel_rsp;
        if (next_krsp) {
            tss_set_kernel_stack(next_krsp);
            smp_this_cpu()->syscall_rsp0 = next_krsp;
        }
    }

    /* Spectre v2 IBPB (TODO-10 S8): flush the branch predictor before entering a
     * different process domain (gated on user-capable structural check). */
    sched_cross_domain_ibpb(prev_task, next_task);

    /* CR3 switch: load per-process page tables if different from current */
    {
        uintptr_t new_cr3 = sched_thread_root(next_task, next_thread);
        uintptr_t cur_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cur_cr3));
        if (new_cr3 != cur_cr3)
            __asm__ volatile("mov %0, %%cr3" : : "r"(new_cr3) : "memory");
    }

    /* KERNEL_GS_BASE switch: save prev thread's TEB, load next thread's TEB.
     * swapgs in the ISR stub handles ring transition; this handles
     * switching between threads with different TEBs (same or different task).
     *
     * Two TODO-04 -17 hardening pieces are baked in here:
     *
     * (1) Exec-pending save-gate: when prev_task is still exec_pending
     *     (task_exec set kernel_gs_base = TEB but the first switch-in
     *     has not yet programmed the MSR), skip the save-before-write.
     *     The MSR holds the stale kernel value from before task_exec,
     *     and saving it here would overwrite the TEB pointer. On the
     *     FIRST ring-3 entry swapgs would then put 0 into user GS_BASE
     *     and every `gs:<off>` read page-faults at CR2=<off>. Root cause
     *     of the original "silent gs:0x40 hang on WHPX" -- the probe
     *     binary surfaced it as CR2=0x30 at user RIP, the TEB address
     *     was known good on the task but the thread slot got zeroed.
     *
     * (2) MSR readback invariant: after msr_write, re-read and fatal-log
     *     on mismatch. Converts a hypervisor that silently swallows the
     *     MSR write into a visible named crash at the write site --
     *     better than the silent TEB corruption that previously had no
     *     diagnostic surface. Cost: one RDMSR per context switch (~30
     *     cycles). Always-on, no debug-build gate. */
    if (prev_task != next_task || prev_thread != next_thread) {
        /* ACQUIRE the TEB publication BEFORE loading the GS slot. task_exec
         * release-stores `teb` AFTER `kernel_gs_base` (see the publication
         * window there), so this order guarantees that a reader observing a
         * non-NULL TEB also observes the matching gs_base.
         *
         * The previous order -- gs_base first, TEB tested later -- could not be
         * fixed by the writer alone: cpu B read gs_base==0, cpu A then stored
         * gs_base and released the TEB, and cpu B went on to observe the fresh
         * TEB and fatal on its STALE zero snapshot. A release store cannot
         * retroactively order a load that already happened, so the ordering
         * must be fixed on BOTH sides. Both switch paths use this order and
         * are kept textually identical for that reason. */
        void *next_thread_teb = __atomic_load_n(
            &next_thr->teb, __ATOMIC_ACQUIRE);
        void *next_task_teb = (next_thread == SCHED_IDLE_TID)
            ? (void *)0
            : __atomic_load_n(&tasks[next_task].teb, __ATOMIC_ACQUIRE);
        uint64_t new_gs = next_thr->kernel_gs_base;
        if (prev_thread != SCHED_IDLE_TID &&
            !__atomic_load_n(&tasks[prev_task].exec_pending,
                             __ATOMIC_ACQUIRE)) {
            prev_thr->kernel_gs_base =
                msr_read(MSR_IA32_KERNEL_GS_BASE);
        }
        /* NULL guard: kernel threads have kernel_gs_base == 0; writing 0
         * would clobber the MSR for no benefit (no swapgs on ring-0 return). */
        if (new_gs) {
            msr_write(MSR_IA32_KERNEL_GS_BASE, new_gs);
            uint64_t rb = msr_read(MSR_IA32_KERNEL_GS_BASE);
            if (rb != new_gs)
                klog(LOG_FATAL, "sched",
                     "MSR_KERNEL_GS_BASE corrupted on preemptive switch: "
                     "wrote=0x%X read=0x%X (task=%u thread=%u)",
                     new_gs, rb,
                     (uint64_t)next_task, (uint64_t)next_thread);
        } else if (next_task_teb || next_thread_teb) {
            /* TEB exists on the task OR on the specific thread but its
             * kernel_gs_base slot is 0. This is FAIL-CLOSED: returning
             * to ring 3 with GS_BASE=0 guarantees a user-mode page
             * fault on the first `gs:<off>` read with no useful
             * diagnostic. Panic now so the corruption is named at the
             * scheduler, not later in user code. Two checks because
             * tasks[].teb is the main-thread TEB and threads[tid].teb
             * covers secondary threads; either one non-NULL is enough
             * to prove ring-3 intent. */
            klog(LOG_FATAL, "sched",
                 "ring-3 task %u thread %u has TEB but kernel_gs_base=0 "
                 "(task.teb=%p thread.teb=%p)",
                 (uint64_t)next_task, (uint64_t)next_thread,
                 (uint64_t)(uintptr_t)next_task_teb,
                 (uint64_t)(uintptr_t)next_thread_teb);
        }
    }

    /* FPU/SIMD + PKRU restore for cooperative path (reuses switch_pku_on) */
    fpu_restore_or_defer_thread(next_thr, switch_pku_on);

    /* Return the correct RSP: idle stack, secondary thread stack, or task stack */
    if (next_thread == SCHED_IDLE_TID)
        return s_idle_thread.rsp;
    if (next_thread > 0)
        return tasks[next_task].threads[next_thread].rsp;
    return tasks[next_task].rsp;
}

/* --- Preemptive scheduler (called from PIT IRQ handler) ---
 *
 * The ISR stub has already saved all registers on the current task's stack.
 * 'frame' points to the saved register state.
 *
 * If it's time to switch:
 *   1. Save the current stack pointer (frame) into current task's TCB
 *   2. Pick the next task
 *   3. Return the next task's saved frame pointer
 *   4. The ISR stub restores from the new frame and iretq's into it
 *
 * If no switch needed, return the same frame pointer.
 */
uint64_t schedule(struct interrupt_frame *frame)
{
    uint32_t prev_task, prev_thread;
    uint32_t next_task, next_thread;
    struct thread *prev_thr, *next_thr;

    /* Statistical tick accounting (process accounting): charge one tick quantum
     * to the running task's user_time_ns (interrupted in ring 3) or
     * kernel_time_ns (ring 0). Runs on EVERY tick -- before the single-task and
     * quantum early-returns below -- so even a lone CPU-bound task accrues time.
     * The quantum is the nominal tick period (NSEC_PER_SEC / live tick freq),
     * re-read each tick so a KeSetTimerResolution rate change is tracked; the
     * freq==0 guard skips charging before the timer is up. RELAXED: an
     * independent monotonic counter, single-writer on the BSP tick path today.
     *
     * DELIBERATELY NOT GATED ON sched_enabled. That flag means "preemption is
     * allowed", not "no task is running": scheduler_disable() wraps ordinary
     * runtime critical sections -- RCU read-side sections and the compositor's
     * whole compose/swap path -- and time spent inside them is still time the
     * current task consumed. Charging only when preemption happened to be
     * enabled produced a systematic under-count for exactly the kernel-heavy
     * work CPU accounting exists to see, and would let a future rate or health
     * policy be evaded by doing the work inside a preemption-disabled region.
     * The gate below still returns early without switching; only the
     * ACCOUNTING is unconditional. */
    {
        uint32_t hz = system_get_freq();
        if (hz && current_task < TASK_MAX && current_thread != SCHED_IDLE_TID) {
            uint64_t quantum_ns = NSEC_PER_SEC / hz;
            struct task *cur = &tasks[current_task];
            if ((frame->cs & 3) == 3)
                __atomic_fetch_add(&cur->user_time_ns, quantum_ns, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&cur->kernel_time_ns, quantum_ns, __ATOMIC_RELAXED);
        }
    }

    /* Match schedule_now: a single-task kernel with multiple runnable
     * kernel threads must still preempt, otherwise any CPU-bound thread
     * in the sole task can monopolize the CPU even when kthread_create
     * added READY siblings. */
    prev_task = current_task;
    prev_thread = current_thread;
    prev_thr = task_thread_slot(prev_task, prev_thread);

    /* Allow switching OUT of the idle thread even when sched_enabled == 0 so
     * an IRQ that wakes a thread in cooperative mode never stalls in idle. */
    if (!sched_enabled && prev_thread != SCHED_IDLE_TID)
        return (uint64_t)frame;

    if (num_tasks <= 1 && tasks[0].num_threads <= 1 &&
        prev_thread != SCHED_IDLE_TID &&
        (tasks[0].state == TASK_RUNNING || tasks[0].state == TASK_READY) &&
        (prev_thr->state == THREAD_RUNNING || prev_thr->state == THREAD_READY))
        return (uint64_t)frame;

    sched_ticks++;

    /* A thread at DISPATCH_LEVEL or above keeps the CPU until it lowers. The TPR
     * usually holds the tick off it, but not in the window where KeRaiseIrql has
     * stored the level and not yet written the TPR. The tick stays counted, so the
     * first one that finds it lower can switch. This comes before the run queue is
     * looked at: no answer could switch it, and the look takes a lock. The frame
     * says which level was interrupted; current_irql is this tick's own by now. */
    if (frame->irql >= DISPATCH_LEVEL)
        return (uint64_t)frame;

    /* When running the idle thread OR when a strictly higher-priority thread
     * is ready in the run queue, preempt immediately instead of waiting for
     * the full SCHED_QUANTUM. */
    if (prev_thread != SCHED_IDLE_TID && sched_ticks < SCHED_QUANTUM) {
        uint64_t bm = sched_rq_bitmap_snapshot();
        uint64_t higher_mask = (prev_thr->sched_prio > 0)
                                   ? ((1ULL << prev_thr->sched_prio) - 1ULL)
                                   : 0ULL;
        if ((bm & higher_mask) == 0ULL)
            return (uint64_t)frame;
    }

    /* Time quantum expired -- switch */
    sched_ticks = 0;
    next_thr = sched_pick_next_thread(&tasks[prev_task], prev_thr);
    next_task = next_thr ? next_thr->parent_task : prev_task;
    next_thread = next_thr ? next_thr->id : prev_thread;

    if (next_task == prev_task && next_thread == prev_thread) {
        if (prev_thread != SCHED_IDLE_TID && tasks[prev_task].state == TASK_READY)
            tasks[prev_task].state = TASK_RUNNING;
        if (prev_thr->state == THREAD_READY)
            prev_thr->state = THREAD_RUNNING;
        return (uint64_t)frame;
    }

    /* Involuntary switch (process accounting): prev_task is being preempted by
     * the periodic tick, not yielding -- the reason is the entry path itself
     * (schedule() = tick ISR, schedule_now() = cooperative yield). */
    if (prev_thread != SCHED_IDLE_TID)
        __atomic_fetch_add(&tasks[prev_task].invol_ctxsw, 1ull, __ATOMIC_RELAXED);

    if (prev_thread == SCHED_IDLE_TID) {
        s_idle_thread.rsp = (uint64_t)frame;
        s_idle_thread.state = THREAD_READY;
    } else {
        if (!__atomic_load_n(&tasks[prev_task].exec_pending, __ATOMIC_ACQUIRE)) {
            if (prev_thread > 0)
                tasks[prev_task].threads[prev_thread].rsp = (uint64_t)frame;
            else
                tasks[prev_task].rsp = (uint64_t)frame;
        }
        if (tasks[prev_task].state == TASK_RUNNING)
            tasks[prev_task].state = TASK_READY;
        if (prev_thr->state == THREAD_RUNNING)
            prev_thr->state = THREAD_READY;
    }

    /* --- Lazy per-thread FPU + PKRU: save prev_thr, restore/defer next_thr --- */
    {
        int switch_pku_on = fpu_pku_active();
        fpu_save_thread(prev_thr, switch_pku_on);
        fpu_restore_or_defer_thread(next_thr, switch_pku_on);
    }

    /* Switch to next task/thread */
    if (next_thread != SCHED_IDLE_TID)
        tasks[next_task].state = TASK_RUNNING;
    next_thr->state = THREAD_RUNNING;

    /* exec_pending stuck detection + adoption evidence (same as yield path) */
    {
        /* ACQUIRE for the same reason as the yield path above. */
        uint32_t adopting = __atomic_load_n(&tasks[next_task].exec_pending,
                                            __ATOMIC_ACQUIRE);

        if (adopting &&
            tasks[next_task].exec_pending_tick &&
            (uptime() - tasks[next_task].exec_pending_tick) > EXEC_PENDING_STUCK_TICKS) {
            klog(LOG_WARN, "sched", "PID %u: exec_pending stuck for %u ticks -- force-clearing",
                 (uint64_t)next_task,
                 (uint64_t)(uptime() - tasks[next_task].exec_pending_tick));
        }
        /* Marked whenever a publication is CONSUMED here, deliberately
         * without a next_thread == 0 gate.
         *
         * Such a gate is locally more precise -- the switch-in returns
         * threads[next_thread].rsp for a secondary thread and
         * tasks[next_task].rsp only for thread 0 -- but it is wrong
         * overall, because the clear below is unconditional. Gating only
         * the mark means a sibling switch-in consumes the flag while
         * skipping the mark, and the later thread-0 switch-in that really
         * does run the exec frame finds nothing left to mark: a binary
         * that RAN would then be reported as never-ran, hiding a genuine
         * failure. Erring the other way (marking a publication whose
         * frame a sibling switch-in swallowed) pushes the ambiguous case
         * toward FAIL, which is the direction u_record_verdict is
         * explicitly built to prefer.
         *
         * For the launcher's own children the two readings coincide:
         * task_create_captured makes a single-threaded task and the
         * loader execs itself, so next_thread is always 0 at this point.
         * The divergence is only reachable for a multi-threaded exec,
         * whose clear-versus-consume semantics are a scheduler design
         * question filed rather than settled here -> see
         * the per-CPU run-queue work in 03-memory-concurrency/TODO-07. */
        if (adopting)
            TASK_UTEST_NOTE_FRAME_ADOPTED(&tasks[next_task]);
    }
    __atomic_store_n(&tasks[next_task].exec_pending, 0u, __ATOMIC_RELEASE);
    tasks[next_task].exec_pending_tick = 0;
    current_task = next_task;
    current_thread = next_thread;

    /* Update TSS rsp0 + per-CPU syscall_rsp0 for the incoming thread's
     * kernel stack.  Per-thread, not per-task, so each thread in a
     * multi-threaded process gets its own ring-0 entry stack. */
    {
        uint64_t next_krsp = next_thr->kernel_rsp;
        if (next_krsp) {
            tss_set_kernel_stack(next_krsp);
            smp_this_cpu()->syscall_rsp0 = next_krsp;
        }
    }

    /* Spectre v2 IBPB (TODO-10 S8): flush the branch predictor before entering a
     * different process domain (gated on user-capable structural check). */
    sched_cross_domain_ibpb(prev_task, next_task);

    /* CR3 switch: load per-process page tables if different from current */
    {
        uintptr_t new_cr3 = sched_thread_root(next_task, next_thread);
        uintptr_t cur_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cur_cr3));
        if (new_cr3 != cur_cr3)
            __asm__ volatile("mov %0, %%cr3" : : "r"(new_cr3) : "memory");
    }

    /* KERNEL_GS_BASE switch -- same two -17 hardening pieces as
     * schedule_now(): exec_pending save-gate + MSR readback invariant. */
    if (prev_task != next_task || prev_thread != next_thread) {
        /* ACQUIRE the TEB publication BEFORE loading the GS slot. task_exec
         * release-stores `teb` AFTER `kernel_gs_base` (see the publication
         * window there), so this order guarantees that a reader observing a
         * non-NULL TEB also observes the matching gs_base.
         *
         * The previous order -- gs_base first, TEB tested later -- could not be
         * fixed by the writer alone: cpu B read gs_base==0, cpu A then stored
         * gs_base and released the TEB, and cpu B went on to observe the fresh
         * TEB and fatal on its STALE zero snapshot. A release store cannot
         * retroactively order a load that already happened, so the ordering
         * must be fixed on BOTH sides. Both switch paths use this order and
         * are kept textually identical for that reason. */
        void *next_thread_teb = __atomic_load_n(
            &next_thr->teb, __ATOMIC_ACQUIRE);
        void *next_task_teb = (next_thread == SCHED_IDLE_TID)
            ? (void *)0
            : __atomic_load_n(&tasks[next_task].teb, __ATOMIC_ACQUIRE);
        uint64_t new_gs = next_thr->kernel_gs_base;
        if (prev_thread != SCHED_IDLE_TID &&
            !__atomic_load_n(&tasks[prev_task].exec_pending,
                             __ATOMIC_ACQUIRE)) {
            prev_thr->kernel_gs_base =
                msr_read(MSR_IA32_KERNEL_GS_BASE);
        }
        if (new_gs) {
            msr_write(MSR_IA32_KERNEL_GS_BASE, new_gs);
            uint64_t rb = msr_read(MSR_IA32_KERNEL_GS_BASE);
            if (rb != new_gs)
                klog(LOG_FATAL, "sched",
                     "MSR_KERNEL_GS_BASE corrupted on cooperative switch: "
                     "wrote=0x%X read=0x%X (task=%u thread=%u)",
                     new_gs, rb,
                     (uint64_t)next_task, (uint64_t)next_thread);
        } else if (next_task_teb || next_thread_teb) {
            /* Fail-closed matching the preemptive path above.
             * Codex HF 2026-04-22: this site was previously LOG_ERROR +
             * continue, which meant a `GetCurrentProcessId` caller
             * that had migrated to the gs:0x40 native fast path would
             * #PF in user mode at CR2=0x40. Promote to LOG_FATAL so
             * both scheduler paths enforce the same invariant. */
            klog(LOG_FATAL, "sched",
                 "ring-3 task %u thread %u has TEB but kernel_gs_base=0 "
                 "(task.teb=%p thread.teb=%p)",
                 (uint64_t)next_task, (uint64_t)next_thread,
                 (uint64_t)(uintptr_t)next_task_teb,
                 (uint64_t)(uintptr_t)next_thread_teb);
        }
    }

    /* Return the correct RSP */
    if (next_thread == SCHED_IDLE_TID)
        return s_idle_thread.rsp;
    if (next_thread > 0)
        return tasks[next_task].threads[next_thread].rsp;
    return tasks[next_task].rsp;
}

void scheduler_enable(void)
{
    sched_ticks = 0;
    sched_enabled = 1;
}

void scheduler_disable(void)
{
    sched_enabled = 0;
}

/* Set once PID 0 owns the SYSTEM primary token. After this point every task is
 * a descendant of a tokened process, so a NULL parent token at fork/create time
 * is an error (tokenless publication == authorization gap) and fails closed.
 * Before it (early kernel-thread bring-up) a NULL token is expected and
 * tolerated -- those threads run KernelMode, which bypasses token checks. */
static int g_primary_tokens_active = 0;

/* Duplicate the creating task's primary token for a new child slot, enforcing
 * the fail-closed policy. Returns 1 with *out set to a fresh Ob-owned primary
 * token (the child owns the reference); 0 with *out = NULL when there is no
 * token to inherit yet (pre-init only); -1 when inheritance must fail closed
 * (parent tokenless after SRM init, or duplication failed). */
static int task_inherit_primary_token(uint32_t parent_pid, ACCESS_TOKEN **out)
{
    ACCESS_TOKEN *pt = (ACCESS_TOKEN *)tasks[parent_pid].token;

    *out = (ACCESS_TOKEN *)0;
    if (pt) {
        ACCESS_TOKEN *dup = NtDuplicateToken(pt, 0, 0, TokenPrimary);
        if (!dup)
            return -1;      /* dup failure -> fail closed */
        *out = dup;
        return 1;
    }
    if (__atomic_load_n(&g_primary_tokens_active, __ATOMIC_ACQUIRE))
        return -1;          /* tokenless parent after init -> fail closed */
    return 0;               /* pre-init: NULL token tolerated */
}

void task_assign_initial_token(void)
{
    /* PID 0 (the initial system process) must own the SYSTEM primary token
     * before any later kernel task is created: children inherit their parent's
     * token at fork/create time, so a token-less PID 0 would leave every
     * descendant token-less (an authorization hole). Called from boot_phase3
     * right after task_init() -- ObpTokenType is registered by ob_init in the
     * prior phase, and no DPC/kworker task has been spawned yet. Idempotent. */
    if (tasks[0].token)
        return;
    tasks[0].token = SeCreateSystemToken();
    if (!tasks[0].token) {
        /* No SYSTEM token means no security baseline: every descendant would be
         * tokenless. This is unreachable in practice (heap is up, the token is
         * small) -- treat an actual failure as fatal rather than boot into a
         * broken authorization model. */
        boot_halt("SRM: PID 0 SYSTEM token creation failed");
    }
    /* PID 0 is built by task_init, not task_create, so it never passes through
     * the creation-path quota wiring. Attach its blocks here, as soon as it
     * has the token whose SID owns them -- otherwise the initial system
     * process would be the one process in the system charging nothing. */
    if (quota_task_init(&tasks[0], (struct access_token *)tasks[0].token) != STATUS_SUCCESS)
        boot_halt("quota: PID 0 quota block creation failed");
    /* Release-store so a concurrent task_inherit_primary_token on another CPU
     * that acquire-loads the flag also observes tasks[0].token (set above). */
    __atomic_store_n(&g_primary_tokens_active, 1, __ATOMIC_RELEASE);
    klog(LOG_INFO, "security", "Token assigned to pid=0 (SYSTEM)");
}

struct task *task_current(void)
{
    return &tasks[current_task];
}

void task_get_cwd(struct task *t, char *out, uint32_t out_size)
{
    uint64_t flags;
    uint32_t i;

    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (!t)
        return;

    spin_lock_irqsave(&t->cwd_lock, &flags);
    for (i = 0; i + 1 < out_size && t->cwd[i]; i++)
        out[i] = t->cwd[i];
    out[i] = '\0';
    spin_unlock_irqrestore(&t->cwd_lock, flags);
}

int task_set_cwd(struct task *t, const char *abs)
{
    uint64_t flags;
    uint32_t len = 0;
    int ret = 0;

    if (!t || !abs)
        return -1;
    while (abs[len])
        len++;
    if (len >= TASK_CWD_MAX)     /* would truncate -- reject, leave cwd unchanged */
        return -1;

    spin_lock_irqsave(&t->cwd_lock, &flags);
    {
        uint32_t i;
        for (i = 0; i < len; i++)
            t->cwd[i] = abs[i];
        t->cwd[len] = '\0';
    }
    spin_unlock_irqrestore(&t->cwd_lock, flags);
    return ret;
}

int task_resolve_path_for(struct task *t, const char *in, char *out,
                          uint32_t out_size)
{
    char cwd[TASK_CWD_MAX];

    /* Drive-qualified input "X:..." -- three shapes, distinguished by the byte
     * after the colon:
     *   "X:\tail" / "X:/tail"  -> ABSOLUTE: resolve from the drive root; cwd is
     *                             irrelevant, so resolve WITHOUT taking cwd_lock
     *                             (concurrent absolute-path opens are a hot
     *                             syscall path and must not serialize on the
     *                             process-wide lock).
     *   "X:tail" / "X:"        -> DRIVE-RELATIVE: resolve `tail` against the
     *                             directory REMEMBERED for drive X. Windows keeps
     *                             that per-drive cwd in the hidden "=X:" env
     *                             variable (TODO-22 s12). When X is the process's
     *                             CURRENT drive, the live task cwd is authoritative
     *                             (and lock-free); otherwise the "=X:" value, or
     *                             the drive root "X:\" when the drive is unset.
     * A non-letter drive falls through to vfs_resolve_path, which rejects it. */
    if (in && in[0] && in[1] == ':') {
        char c0 = in[0];
        int is_letter = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
        char c2 = in[2];
        if (!is_letter || c2 == '\\' || c2 == '/')
            return vfs_resolve_path("C:\\", in, out, out_size);

        /* Drive-relative "X:tail" whose TAIL is ITSELF drive-qualified ("D:C:\..")
         * is malformed: vfs_resolve_path would take the drive from the tail and
         * silently cross to that other volume (a cross-drive delete/overwrite via
         * NtDeleteFile). Fail closed. c2 is a non-separator here; read in[3] only
         * when c2 is a letter (so in[2] is non-NUL and in[3] is in bounds). */
        if (((c2 >= 'A' && c2 <= 'Z') || (c2 >= 'a' && c2 <= 'z')) && in[3] == ':')
            return -1;

        {
            char drive = (c0 >= 'a' && c0 <= 'z') ? (char)(c0 - 32) : c0;
            char base[TASK_CWD_MAX];
            char cdrv;
            int glen;

            task_get_cwd(t, cwd, sizeof(cwd));
            cdrv = (cwd[0] >= 'a' && cwd[0] <= 'z') ? (char)(cwd[0] - 32) : cwd[0];
            if (cwd[0] && cwd[1] == ':' && cdrv == drive)
                return vfs_resolve_path(cwd, &in[2], out, out_size);  /* current drive */

            /* Other drive: the remembered "=X:" directory. env_get_drive_cwd
             * fills the "X:\" root on a genuinely UNSET drive (returns 3, base =
             * "X:\") -- that flows through normally and correctly resolves from the
             * root. But a "=X:" set directly via env_set / a custom CreateProcess
             * block may be up to ENV_VALUE_MAX bytes -- far past TASK_CWD_MAX -- in
             * which case the getter TRUNCATES into `base` and returns the FULL
             * length. Such a value is PRESENT but unrepresentable: falling back to
             * the root would silently RETARGET the operation to "X:\tail" (a wrong,
             * possibly destructive path), so FAIL CLOSED instead (adversarial
             * re-review). glen < 0 (bad arg) is likewise a hard failure. */
            glen = env_get_drive_cwd(t, drive, base, sizeof(base));
            if (glen < 0 || (uint32_t)glen >= sizeof(base))
                return -1;   /* unrepresentable remembered dir -> reject, never retarget */
            return vfs_resolve_path(base, &in[2], out, out_size);
        }
    }

    task_get_cwd(t, cwd, sizeof(cwd));
    if (!cwd[0]) {               /* defensive: a task with no cwd resolves from root */
        cwd[0] = 'C'; cwd[1] = ':'; cwd[2] = '\\'; cwd[3] = '\0';
    }
    return vfs_resolve_path(cwd, in, out, out_size);
}

int task_resolve_path(const char *in, char *out, uint32_t out_size)
{
    return task_resolve_path_for(task_current(), in, out, out_size);
}

uint32_t task_count(void)
{
    return num_tasks;
}

struct task *task_get_by_pid(uint32_t pid)
{
    if (pid >= TASK_MAX)
        return (struct task *)0;
    if (!__atomic_load_n(&tasks[pid].published, __ATOMIC_ACQUIRE))
        return (struct task *)0;
    return &tasks[pid];
}

/* ============================================================================
 * Process accounting metrics (CPU / I/O / wakeup / timer)
 *
 * The counting seams declared in task.h. Every one is a lock-free RELAXED
 * atomic add on a per-task counter: no lock, no allocation, no logging, so all
 * of them are safe in interrupt context and beneath a caller's spinlock. That
 * is a REQUIREMENT rather than an optimization -- a wait grant is counted while
 * the waking primitive still holds its own lock, and the quota subsystem's
 * chain-charge path may not be entered there at all (quota.h forbids nested
 * entry and its owner-side discovery takes three irqsave sections per charge).
 * Metric recording therefore enters ZERO quota block critical sections and does
 * not participate in the QUOTA_BUDGET_* charge-path contract.
 * ========================================================================== */

void task_acct_note_read_io(struct task *t, uint64_t bytes)
{
    if (!t || !bytes)
        return;
    __atomic_fetch_add(&t->io_read_count, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->io_read_bytes, bytes, __ATOMIC_RELAXED);
}

void task_acct_note_write_io(struct task *t, uint64_t bytes)
{
    if (!t || !bytes)
        return;
    __atomic_fetch_add(&t->io_write_count, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->io_write_bytes, bytes, __ATOMIC_RELAXED);
}

void task_acct_note_control_io(struct task *t, uint64_t bytes)
{
    if (!t)
        return;
    __atomic_fetch_add(&t->io_other_count, 1ull, __ATOMIC_RELAXED);
    if (bytes)
        __atomic_fetch_add(&t->io_other_bytes, bytes, __ATOMIC_RELAXED);
}

void task_acct_note_wakeup(struct task *t, uint32_t prev_state)
{
    /* ONLY a thread that was actually waiting counts. Re-readying an already
     * runnable thread satisfies no wait, and counting it would let a primitive
     * that wakes its whole queue report one wakeup per member per signal even
     * when a single member was blocked. */
    if (!t || prev_state != THREAD_BLOCKED)
        return;
    __atomic_fetch_add(&t->wakeup_count, 1ull, __ATOMIC_RELAXED);
}

void task_acct_note_timer_create(struct task *t)
{
    if (!t)
        return;
    __atomic_fetch_add(&t->timer_create_count, 1ull, __ATOMIC_RELAXED);
}

/* Relaxed load helper: every metric is an independent monotonic counter, so no
 * acquire is needed and none is implied to the caller. */
static uint64_t task_acct_load(const uint64_t *field)
{
    return __atomic_load_n(field, __ATOMIC_RELAXED);
}

void task_acct_sample(const struct task *t, task_acct_sample_t *out)
{
    if (!out)
        return;

    /* Zero FIRST so an unknown task yields an all-zero sample rather than
     * stack residue a caller would divide into a nonsense rate. */
    out->timestamp_ns      = 0;
    out->user_time_ns      = 0;
    out->kernel_time_ns    = 0;
    out->io_read_count     = 0;
    out->io_read_bytes     = 0;
    out->io_write_count    = 0;
    out->io_write_bytes    = 0;
    out->io_other_count    = 0;
    out->io_other_bytes    = 0;
    out->wakeup_count      = 0;
    out->timer_create_count = 0;
    if (!t)
        return;

    /* One timestamp for the whole sample: the consumer divides the difference
     * of two samples by the difference of their timestamps, so the stamp must
     * belong to this read and not to a later one. Taken BEFORE the counters so
     * an interrupted sample under-reports the rate rather than over-reports it
     * (a stamp taken afterwards would pair old counts with a newer clock). */
    out->timestamp_ns       = uptime_ns();
    out->user_time_ns       = task_acct_load(&t->user_time_ns);
    out->kernel_time_ns     = task_acct_load(&t->kernel_time_ns);
    out->io_read_count      = task_acct_load(&t->io_read_count);
    out->io_read_bytes      = task_acct_load(&t->io_read_bytes);
    out->io_write_count     = task_acct_load(&t->io_write_count);
    out->io_write_bytes     = task_acct_load(&t->io_write_bytes);
    out->io_other_count     = task_acct_load(&t->io_other_count);
    out->io_other_bytes     = task_acct_load(&t->io_other_bytes);
    out->wakeup_count       = task_acct_load(&t->wakeup_count);
    out->timer_create_count = task_acct_load(&t->timer_create_count);
}

void task_acct_capture_base(const struct task *t, struct task_acct_base *out)
{
    if (!out)
        return;

    out->user_time_ns   = 0;
    out->kernel_time_ns = 0;
    out->io_read_count  = 0;
    out->io_read_bytes  = 0;
    out->io_write_count = 0;
    out->io_write_bytes = 0;
    out->io_other_count = 0;
    out->io_other_bytes = 0;
    out->wakeup_count   = 0;
    out->timer_create_count = 0;
    if (!t)
        return;

    out->user_time_ns   = task_acct_load(&t->user_time_ns);
    out->kernel_time_ns = task_acct_load(&t->kernel_time_ns);
    out->io_read_count  = task_acct_load(&t->io_read_count);
    out->io_read_bytes  = task_acct_load(&t->io_read_bytes);
    out->io_write_count = task_acct_load(&t->io_write_count);
    out->io_write_bytes = task_acct_load(&t->io_write_bytes);
    out->io_other_count = task_acct_load(&t->io_other_count);
    out->io_other_bytes = task_acct_load(&t->io_other_bytes);
    out->wakeup_count   = task_acct_load(&t->wakeup_count);
    out->timer_create_count = task_acct_load(&t->timer_create_count);
}

/* Saturating subtract: a baseline can never legitimately exceed the live
 * counter (both come from the same monotonic field), so an inversion means the
 * counter was reset under a live baseline -- a slot reused without clearing the
 * membership. Reporting 0 there loses one member's contribution; wrapping would
 * add ~2^64 to a job's aggregate and make every derived rate meaningless. */
static uint64_t task_acct_sub_sat(uint64_t now, uint64_t base)
{
    return (now > base) ? (now - base) : 0ull;
}

void task_acct_delta_fields(const struct task_acct_base *now,
                            const struct task_acct_base *base,
                            struct task_acct_base *out)
{
    if (!out || !now)
        return;
    if (!base) {
        *out = *now;                     /* no baseline: the whole lifetime */
        return;
    }

    out->user_time_ns   = task_acct_sub_sat(now->user_time_ns,   base->user_time_ns);
    out->kernel_time_ns = task_acct_sub_sat(now->kernel_time_ns, base->kernel_time_ns);
    out->io_read_count  = task_acct_sub_sat(now->io_read_count,  base->io_read_count);
    out->io_read_bytes  = task_acct_sub_sat(now->io_read_bytes,  base->io_read_bytes);
    out->io_write_count = task_acct_sub_sat(now->io_write_count, base->io_write_count);
    out->io_write_bytes = task_acct_sub_sat(now->io_write_bytes, base->io_write_bytes);
    out->io_other_count = task_acct_sub_sat(now->io_other_count, base->io_other_count);
    out->io_other_bytes = task_acct_sub_sat(now->io_other_bytes, base->io_other_bytes);
    out->wakeup_count   = task_acct_sub_sat(now->wakeup_count,   base->wakeup_count);
    out->timer_create_count =
        task_acct_sub_sat(now->timer_create_count, base->timer_create_count);
}

void task_acct_delta_since(const struct task *t, const struct task_acct_base *base,
                           struct task_acct_base *out)
{
    struct task_acct_base now;

    if (!out)
        return;
    task_acct_capture_base(t, &now);
    task_acct_delta_fields(&now, base, out);
}

/* ============================================================================
 * Process lifecycle functions
 * ============================================================================ */

/* Simple memcpy for stack duplication */
static void task_memcpy(uint8_t *dst, const uint8_t *src, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++)
        dst[i] = src[i];
}

#ifdef KERNEL_TESTS
/* --- Run-boundary reap interlock, fork side ---------------------------------
 *
 * The launcher's reap (u_capture_reap_tree, test_usermode.c) tears down the
 * capture-owning descendant tree of a finished test binary. It enumerates that
 * tree by walking the task table, and until this interlock existed nothing
 * stopped a descendant publishing a NEW forked child in the instant after the
 * walk passed its slot: the reap observes num_tasks while task_fork advances
 * it, so the reap's survivor count described the walk rather than the tree.
 *
 * The fix is not another walk. It is to make the two operations take the SAME
 * lock -- pgroup_jobctl_lock, which every publication site already holds
 * across num_tasks++ -- so admission and publication are ordered with respect
 * to the reap's latch, and to bound the forks that were already in flight when
 * the latch went up. Two halves, and both are needed:
 *
 *   ADMIT  refuses outright if the parent's capture OWNER is latched, and
 *          otherwise records that this task is now constructing a
 *          capture-inheriting child.
 *   DONE   clears that record -- and is called from every failure return AND
 *          from the successful tail, after the Object Manager registrations
 *          rather than at num_tasks++, because publication is not the end of
 *          the constructor.
 *
 * The cost stays off the general fork path: a parent that carries no capture
 * takes neither the lock nor the scan, which is the one place a test-framework
 * concern is allowed to touch fork at all. */
static int task_utest_fork_admit(uint32_t parent_pid, int *registered)
{
    uint64_t jf;
    uint32_t owner;
    int admitted = 1;

    *registered = 0;

    /* Bounds-check the PARENT too, for the same reason the owner is checked
     * below. The only caller passes current_task, so this cannot fire today;
     * a function whose entire argument is defensive indexing should not have
     * one unguarded index in it. */
    if (parent_pid >= TASK_MAX)
        return 1;

    /* Non-captured parents -- every fork in a release-shaped workload -- pay
     * exactly this predicate, and nothing more.
     *
     * The read is unlocked. It is NOT true that capture ownership never
     * changes after publication -- task_utest_capture_unlink clears both
     * utest_capture_active and utest_capture_owner_pid from task_cleanup,
     * post-publication -- so the honest justification is narrower: that
     * unlink runs only on a task already in TASK_DEAD, and a task executing
     * its own task_fork is by definition not dead. That argument rests on the
     * single-global-current_task dispatch invariant, and is exactly what the
     * per-CPU run-queue work removes; when 03-memory-concurrency/TODO-07
     * lands, this read needs the lock. */
    if (!tasks[parent_pid].utest_capture_active)
        return 1;

    jf = pgroup_jobctl_lock();
    owner = tasks[parent_pid].utest_capture_owner_pid;
    /* Bounds-check before indexing: utest_capture_owner_pid is inherited
     * across an unbounded fork chain, and a slot corrupted anywhere along it
     * would otherwise index the task array out of range from inside a
     * spinlock.
     *
     * Out of range FAILS CLOSED. Treating it as "no owner to latch" and
     * admitting the fork looks like the conservative choice and is the exact
     * opposite: the parent still carries utest_capture_active, so the child
     * inherits the same unresolvable ownership, no valid owner's latch can
     * ever refuse it, and no valid owner's census can ever see it. The
     * defensive check would have turned corrupt capture metadata into a
     * silent publication invisible to the machinery built to account for it.
     * A parent claiming capture under an owner that cannot exist is not a
     * fork worth completing.
     *
     * This is also what lets utest_capture_fork_owner be trusted downstream:
     * it is written only on the branch below, so whenever the count is
     * non-zero the recorded owner is a real in-range pid. (The field is
     * zeroed at construction and pid 0 is a VALID task, so zero is not an
     * "invalid" sentinel -- it is simply never consulted, because the census
     * reads the owner only when the count is non-zero.) */
    /* The decision itself is the pure predicate in task.h, so the branches
     * that only a fault reaches -- an impossible owner, a saturated count --
     * are drivable by assertion instead of only by a broken system. This
     * function keeps what genuinely needs the lock: reading the owner's latch
     * and committing the registration. */
    admitted = task_utest_fork_admit_decide(
        1, owner,
        (owner < TASK_MAX) ? (int)tasks[owner].utest_capture_reaping : 0,
        tasks[parent_pid].utest_capture_fork_inflight, registered);

    if (*registered) {
        /* The owner is recorded ALONGSIDE the count, under the same lock,
         * because the count alone is unattributable once this task dies: the
         * reap's cleanup unlinks utest_capture_owner_pid while the
         * registration necessarily stays. Every registration on a slot shares
         * one owner -- a task's capture ownership is fixed before it is
         * published -- so a plain assignment is correct even for a second
         * concurrent fork by a sibling thread. */
        tasks[parent_pid].utest_capture_fork_owner = owner;
        tasks[parent_pid].utest_capture_fork_inflight++;
    }
    pgroup_jobctl_unlock(jf);
    return admitted;
}

/* Release a registration taken by task_utest_fork_admit.
 *
 * Driven by the CALLER's local flag rather than by re-reading the count, and
 * that is not a micro-optimisation. With a count there are up to THREAD_MAX
 * writers per task, so an unlocked read would be a genuine data race, and a
 * locked read still could not tell whether THIS invocation was one of the
 * registrations it sees. The local flag is the only thing that knows. */
static void task_utest_fork_done(uint32_t parent_pid, int registered)
{
    uint64_t jf;

    if (!registered)
        return;

    jf = pgroup_jobctl_lock();
    if (tasks[parent_pid].utest_capture_fork_inflight != 0)
        tasks[parent_pid].utest_capture_fork_inflight--;
    pgroup_jobctl_unlock(jf);
}

/* Test shim over the pure admission decision -- see the header. */
int test_usermode_fork_admit_decide(int parent_captured, uint32_t owner_pid,
                                    int owner_reaping, uint32_t inflight,
                                    int *out_register)
{
    return task_utest_fork_admit_decide(parent_captured, owner_pid,
                                        owner_reaping, inflight, out_register);
}

void task_utest_capture_reap_latch(uint32_t owner_pid)
{
    uint64_t jf;

    if (owner_pid >= TASK_MAX)
        return;

    jf = pgroup_jobctl_lock();
    tasks[owner_pid].utest_capture_reaping = 1;
    pgroup_jobctl_unlock(jf);
}

uint32_t task_utest_capture_fork_pending_count(uint32_t owner_pid,
                                              uint32_t *stranded)
{
    uint64_t jf;
    uint32_t pid;
    uint32_t limit;
    uint32_t live = 0;
    uint32_t dead = 0;

    jf = pgroup_jobctl_lock();
    limit = num_tasks < TASK_MAX ? num_tasks : TASK_MAX;
    for (pid = 0; pid < limit; pid++) {
        if (tasks[pid].utest_capture_fork_inflight == 0)
            continue;
        /* Scoped by the recorded owner, NOT by utest_capture_owner_pid: the
         * latter is cleared by task_cleanup's unlink, and a stranded
         * registration outlives exactly that. An unscoped count would charge
         * one binary's mid-fork death to every binary after it, for the rest
         * of the boot, because slots are never reused. */
        if (tasks[pid].utest_capture_fork_owner != owner_pid)
            continue;
        /* The DEAD split is the honest half of the answer. A forker
         * terminated between admission and its release never reaches the
         * decrement, so waiting on it would burn the whole drain bound and
         * change nothing -- which is why it is not counted as LIVE. But it is
         * not nothing either: that constructor may still publish, so the tree
         * is not frozen and the census is not exact. Reporting the two
         * separately lets the reap wait on what waiting can fix and downgrade
         * on what it cannot, instead of choosing one failure or the other.
         *
         * `state` is the one input here NOT covered by this lock -- it is
         * written with a plain store by task_terminate_remote and the exit
         * paths. That is sound only because the transition this reads is
         * monotonic (a slot goes to TASK_DEAD once and is never reused within
         * a boot), so a stale read can only mis-classify in the safe
         * direction: counting a just-died forker as LIVE costs one more drain
         * round, never a false exact. It is not lock-ordered, and it should
         * not be described as if it were. */
        if (tasks[pid].state == TASK_DEAD)
            dead += tasks[pid].utest_capture_fork_inflight;
        else
            live += tasks[pid].utest_capture_fork_inflight;
    }
    pgroup_jobctl_unlock(jf);
    if (stranded)
        *stranded = dead;
    return live;
}
#define TASK_UTEST_FORK_ADMIT(p, regp) \
    task_utest_fork_admit((uint32_t)(p), (regp))
#define TASK_UTEST_FORK_DONE(p, reg) \
    task_utest_fork_done((uint32_t)(p), (reg))
#else
/* The release flavor still WRITES through `regp` and consumes `reg`, so the
 * caller's local stays used in both flavors rather than needing a `(void)`
 * cast that a later reader would have to decode. */
#define TASK_UTEST_FORK_ADMIT(p, regp) ((void)(p), *(regp) = 0, 1)
#define TASK_UTEST_FORK_DONE(p, reg)   ((void)(p), (void)(reg))
#endif

/* A root holding a copy of what `parent` owns, or 0 for no memory. */
static uintptr_t fork_address_space(uintptr_t parent, const struct vm_space *memory)
{
    uint32_t saved = fault_site_enter(FAULT_SITE_FORK_CHILD_PML4);
    uintptr_t root = parent ? vmm_create_user_pml4() : 0;

    /* The records first: a full table costs no copied page. */
    if (root && (kusd_map(root) != 0 ||
                 pe_root_clone(parent, root) != 0 || exec_root_clone(parent, root) != 0 ||
                 vmm_copy_user_pages(parent, root, SECTION_VIEW_BASE, USER_VM_LIMIT) != 0 ||
                 user_vm_fork(memory, root) != USER_VM_OK)) {
        vmm_destroy_user_pml4(root);
        root = 0;
    }
    fault_site_restore(saved);
    return root;
}

/* Put the child's identity in its copy of a TEB. */
static void fork_teb_owner(uintptr_t root, const void *teb, uint32_t pid)
{
    uintptr_t phys;
    uint64_t prot;
    TEB *copy;

    if (!teb || !vmm_user_leaf(root, (uintptr_t)teb, &phys, &prot))
        return;
    copy = (TEB *)mm_phys_to_hhdm(phys);
    copy->ClientId.UniqueProcess = pid;
    copy->ClientId.UniqueThread = 0;
}

static int task_fork_held(struct interrupt_frame *frame, const struct vm_space *memory)
{
    uint32_t child_pid;
    uint8_t *kstack;
    uint64_t *sp;
    uint64_t parent_pid_val = current_task;
    /* The thread that forks: the child's only thread is a copy of it. */
    const struct thread *caller = &tasks[current_task].threads[current_thread];
    uintptr_t root;
    struct syscall_filter *inherited_filter = (struct syscall_filter *)0;
    ACCESS_TOKEN *inherited_token = (ACCESS_TOKEN *)0;
    uint64_t parent_mit;
    /* Set by the reap-interlock admission below; every exit past it releases
     * the registration it names. Declared with the other fork-wide state
     * because the release sites are spread across all nine of them. */
    int fork_registered;

    /* Single parent mitigation snapshot used for BOTH the NO_CHILD reject and
     * child inheritance, so an in-flight parent policy change linearizes at
     * this one acquire load (the child either fully predates or fully postdates
     * it). MIT_NO_CHILD_PROCESS: a fork is child creation, so a parent that
     * pledged no children cannot fork. The reject sits BEFORE the capacity
     * check so a policy-blocked fork returns silently in every capacity state
     * (never reaching the TASK_MAX log path) -- and before any allocation. */
    parent_mit = __atomic_load_n(&tasks[parent_pid_val].mitigation_flags,
                                 __ATOMIC_ACQUIRE);
    if (parent_mit & MIT_NO_CHILD_PROCESS)
        return -1;  /* silent: a ring-3 loop retrying a blocked fork must not hammer the global klog lock */

    /* Reap-interlock admission, and its PLACEMENT is the load-bearing part.
     *
     * It sits after the capacity check and before the filter clone because
     * this is the last point at which a refusal owns nothing: one block later
     * this function holds a cloned syscall filter, then a duplicated primary
     * token, then a deep copy of the parent's unveil set, and a bare return
     * from any of those points would leak all three. Refusing here is a plain
     * return, exactly like the MIT_NO_CHILD_PROCESS reject above -- and
     * SILENT for the same reason: a ring-3 loop forking through its own
     * teardown is precisely the workload that trips this, and logging it would
     * hand that loop the global klog lock once per iteration.
     *
     * The other half of that placement is an obligation: every failure return
     * BELOW must now release what this took. They all do -- see the
     * TASK_UTEST_FORK_DONE call added to each unwind ladder, and the one on
     * the success tail after the Object Manager registrations. */
    if (!TASK_UTEST_FORK_ADMIT(parent_pid_val, &fork_registered))
        return -1;

    /* Syscall filter: a fork is "become a copy of me", so the child MUST
     * inherit the parent's filter unconditionally -- a sandbox a child could
     * escape via fork is no sandbox (seccomp semantics). This differs from
     * NtCreateProcess, which launches a different image and gates inheritance
     * on SYSCALL_FILTER_INHERIT. Clone FIRST, before allocating the child
     * kernel/user stacks, so a clone-alloc failure fails the fork CLOSED
     * without leaking those stacks (and never runs an unsandboxed child).
     * Reading the parent snapshot locklessly is safe: it is immutable and
     * never freed while the parent lives. */
    /* Clone filter, duplicate primary token, and reserve exclusive unpublished
     * task slot with local IRQs masked so all three transfer directly into
     * thread_current()->create_txn with zero cancellation leak window. */
    {
        uint64_t step_irq = local_irq_save();
        struct syscall_filter *pf = __atomic_load_n(
            &tasks[parent_pid_val].syscall_filter, __ATOMIC_ACQUIRE);
        int slot;

        if (pf) {
            inherited_filter = syscall_filter_clone(pf);
            if (!inherited_filter) {
                local_irq_restore(step_irq);
                klog(LOG_ERROR, "sched",
                     "task_fork: filter clone failed; failing fork closed");
                TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
                return -1;
            }
        }
        if (task_inherit_primary_token((uint32_t)parent_pid_val, &inherited_token) < 0) {
            if (inherited_filter)
                kfree(inherited_filter);
            local_irq_restore(step_irq);
            klog(LOG_ERROR, "sched",
                 "task_fork: primary-token inheritance failed; failing fork closed");
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
        slot = task_reserve_slot(inherited_token, inherited_filter);
        if (slot < 0) {
            if (inherited_token)
                PsDereferencePrimaryToken(inherited_token);
            if (inherited_filter)
                kfree(inherited_filter);
            local_irq_restore(step_irq);
            klog(LOG_ERROR, "sched", "task_fork: max tasks reached");
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
        child_pid = (uint32_t)slot;
        local_irq_restore(step_irq);
    }

    /* Inherit pledge_mask + a deep copy of the unveil set into the child BEFORE
     * any stack allocation, so an OOM clone fails the fork CLOSED with only the
     * token/filter to release (like the stack-alloc paths below) -- a fork child
     * must never escape the parent's restrictions by starting unrestricted.
     * Runs before task_publish_slot() publishes the child. */
    {
        uint64_t step_irq = local_irq_save();
        int urc = pledge_unveil_inherit(&tasks[child_pid], &tasks[parent_pid_val]);
        if (urc == 0 && thread_current())
            thread_current()->create_txn.unveil_inited = 1u;
        local_irq_restore(step_irq);
        if (urc != 0) {
            klog(LOG_ERROR, "sched",
                 "task_fork: pledge/unveil inheritance OOM; failing fork closed");
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* The child's PID must be set BEFORE job inheritance: ob_job_assign records
     * child->pid into the job's member array, and a fresh/reused slot still
     * holds a stale (often 0) pid until the TCB init block below. Recording PID
     * 0 would leave the real child unfindable on exit (ref leak) and let
     * NtTerminateJobObject resolve pid 0 and kill the system task. The pid is
     * just the slot index; the TCB init block re-assigns it idempotently.
     * state=TASK_READY is likewise set first so ob_job_assign's under-lock
     * liveness check does not see a reused slot's stale TASK_DEAD. */
    tasks[child_pid].pid = child_pid;
    tasks[child_pid].state = TASK_READY;
    tasks[child_pid].job_absorb.active = 0;
    tasks[child_pid].job_lock.flag = 0;   /* unlocked; guards t->job for assign/detach */
    event_init(&tasks[child_pid].exit_event, "task_exit", EVENT_MANUAL_RESET, 0);
    tasks[child_pid].ob_process_obj = NULL;
    tasks[child_pid].nt_auto_reap   = 0;
    tasks[child_pid].cleaned_up     = 0;
    /* Quota stale-slot reset BEFORE the job inherit: joining a job reads
     * task->quota under task->quota_lock, so a reused slot must not present a
     * prior tenant's freed block or a stale lock word (see task_create). */
    tasks[child_pid].quota = NULL;
    tasks[child_pid].quota_user = NULL;
    tasks[child_pid].quota_lock.flag = 0;
    /* Same reset the other two constructors perform, and this path needs it MOST.
     * The job inherit immediately below reaches ob_job_assign, which quiesces the
     * child's charge gate; a recycled slot that inherited the previous tenant's
     * SEALED gate would fail that quiesce, and ob_job_fork_inherit maps any
     * failure to -1 -- so EVERY fork by a job member into such a slot would be
     * refused outright. The stale ledger pointer is cleared for the same
     * slot-reuse reason, and is not ours to release (the previous tenant's reap
     * already dropped the task's reference). */
    atomic64_set(&tasks[child_pid].quota_gate,
                 QUOTA_GATE_PACK(QUOTA_GATE_OPEN, 0));
    tasks[child_pid].quota_ledger = NULL;
    tasks[child_pid].quota_policy_lock.flag = 0;
    quota_policy_reset(&tasks[child_pid]);  /* per-process, never inherited (see task_create) */
    fault_site_reset_task(&tasks[child_pid]);  /* arm is per-process, never inherited */
    /* Same rule for the harness self-report: the child gets a fresh
     * NONE, so a forked child's own UTEST_END is its FIRST submission
     * rather than a repeat of the parent's. */
    TASK_UTEST_REPORT_RESET(&tasks[child_pid]);
    /* Output capture starts from the same "not captured" baseline as
     * every constructor, then below (once child_pid's slot is otherwise
     * fully built) INHERITS the parent's ownership unchanged -- the
     * OPPOSITE of the self-report reset just above, because a captured
     * binary's descendant output still belongs to the same binary. */
    TASK_UTEST_CAPTURE_RESET(&tasks[child_pid]);
    /* Loader evidence follows the self-report, not the capture ownership:
     * the record describes ONE loader invocation, and a fork descendant
     * did not perform it. Inheriting it would let a child that never
     * loaded anything present its parent's reached_exec to the launcher. */
    TASK_UTEST_LOADER_RESET(&tasks[child_pid]);

    /* Inherit the parent's Job Object membership BEFORE num_tasks++ publishes
     * the child, so a fork can never be used to escape a job's active-process
     * limit or job-wide termination. Fails the fork CLOSED if the parent's job
     * is terminated or at capacity. Rolled back (ob_job_detach_task) on every
     * later fork-failure path, symmetric with pledge/unveil. */
    {
        uint64_t step_irq = local_irq_save();
        int jrc = ob_job_fork_inherit(&tasks[child_pid], &tasks[parent_pid_val]);
        if (jrc == 0 && thread_current())
            thread_current()->create_txn.job_joined = 1u;
        local_irq_restore(step_irq);
        if (jrc != 0) {
            klog(LOG_ERROR, "sched",
                 "task_fork: job inheritance rejected (terminated/at-limit); "
                 "failing fork closed");
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* The child gets its OWN process block but SHARES its parent's user block,
     * so forking cannot multiply a user's budget. Rolled back on every later
     * fork-failure path. */
    {
        uint64_t step_irq = local_irq_save();
        NTSTATUS qst = quota_task_init(&tasks[child_pid], inherited_token);
        if (qst == STATUS_SUCCESS && thread_current())
            thread_current()->create_txn.quota_inited = 1u;
        local_irq_restore(step_irq);
        if (qst != STATUS_SUCCESS) {
            klog(LOG_ERROR, "sched", "task_fork: quota block allocation failed");
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* Allocate kernel stack for child */
    {
        uint64_t step_irq = local_irq_save();
        kstack = task_kstack_alloc();
        if (kstack && thread_current())
            thread_current()->create_txn.kstack = kstack;
        local_irq_restore(step_irq);
        if (!kstack) {
            klog(LOG_ERROR, "sched", "task_fork: cannot allocate kernel stack");
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* The child's address space: a copy of every page the parent owns, at the
     * same addresses, so the child's RIP, RSP and every pointer in the copy
     * stay valid. Built before task_publish_slot() publishes the child, which
     * cannot be rolled back. */
    {
        uint64_t step_irq = local_irq_save();
        root = fork_address_space(tasks[parent_pid_val].cr3, memory);
        if (root) {
            tasks[child_pid].cr3 = root;
            if (thread_current())
                thread_current()->create_txn.cr3 = root;
        }
        local_irq_restore(step_irq);
        if (!root) {
            klog(LOG_ERROR, "sched", "task_fork: cannot copy PID %u's address space",
                 (uint64_t)parent_pid_val);
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* NOTE: fork does NOT copy the parent environment into the child here. A
     * naive env_copy in this window blocks on the parent's environ_lock (a
     * sleeping mutex) BETWEEN ob_job_fork_inherit (child joined the job) and
     * num_tasks++ (child published); a concurrent job termination during that
     * yield snapshots child_pid, finds it not-yet-published, skips it, and the
     * fork then publishes a live child in a terminated job. Race-safe env
     * inheritance across EVERY constructor (this fork; the shared task_create that
     * NtCreateProcess and boot/desktop launchers use) needs
     * the job-membership/publication window made atomic w.r.t. termination -- owned
     * by the child-creation env_copy wiring (02-kernel-core/TODO-12 s7). SYS_EXEC
     * with envp==NULL still inherits whatever
     * environ the task holds (execv semantics); that path is correct
     * independent of this gap. */


    /* Build the child's interrupt frame on its kernel stack.
     * Copy the parent's frame, but adjust: child gets rax=0, parent gets child_pid.
     * The child's RSP (in the frame) needs to point to the child's user stack
     * at the same relative offset as the parent's. */
    sp = (uint64_t *)(kstack + TASK_STACK_SIZE);
    sp = (uint64_t *)((uint64_t)sp & ~0xFULL);
    sp -= 22;

    /* Copy the parent's interrupt frame */
    task_memcpy((uint8_t *)sp, (const uint8_t *)frame, 22 * sizeof(uint64_t));

    /* The child's RSP is the caller's: its stack copy sits at the same
     * address in its own root. */

    /* Child gets return value 0 */
    sp[14] = 0;  /* rax = 0 for child */
    ((struct interrupt_frame *)sp)->irql = PASSIVE_LEVEL;   /* it returns to ring 3 */

    /* Initialize child TCB */
    tasks[child_pid].pid = child_pid;
    tasks[child_pid].state = TASK_READY;
    /* NOTE: job_absorb is deliberately NOT reset here. Like `job`, it is owned
     * by the earlier ob_job_fork_inherit call above, which may already have
     * recorded what the inherited job absorbed; clearing it here would strand
     * that amount in the job forever. It is zeroed in the pre-inherit block. */
    tasks[child_pid].rsp = (uint64_t)sp;
    tasks[child_pid].stack_base = kstack;
    tasks[child_pid].kernel_rsp = (uint64_t)(kstack + TASK_STACK_SIZE);
    /* Initialize thread 0 (main). Mirrors task_create -- without
     * these the child is invisible to find_next_task because
     * num_threads stays at 0 from the zero-init slot and the
     * scheduler's `thread_idx >= num_threads` guard skips the task
     * entirely. Root cause of the 2026-04-21 test_process fork-hang:
     * forked children were created but never dispatched. */
    tasks[child_pid].num_threads = 1;
    mutex_init(&tasks[child_pid].thread_lock, "threads");
    tasks[child_pid].threads[0].id = 0;
    tasks[child_pid].threads[0].state = THREAD_READY;
    tasks[child_pid].threads[0].stack_base = (uint8_t *)0;
    tasks[child_pid].threads[0].stack_size = 0;
    tasks[child_pid].threads[0].parent_task = child_pid;
    tasks[child_pid].threads[0].join_tid = -1;
    tasks[child_pid].threads[0].event_blocked_on = (struct event *)0;
    {
        uint8_t child_sp = (tasks[parent_pid_val].cr3 != 0 ||
                            tasks[parent_pid_val].user_stack_base != (uint8_t *)0)
                               ? (uint8_t)SCHED_PRIO_USER
                               : (uint8_t)SCHED_PRIO_KERNEL;
        uint32_t child_nt = sched_prio_to_nt(child_sp);
        tasks[child_pid].threads[0].priority        = child_nt;
        tasks[child_pid].threads[0].base_priority   = child_nt;
        tasks[child_pid].threads[0].sched_prio      = child_sp;
        tasks[child_pid].threads[0].sched_base_prio = child_sp;
        memset(tasks[child_pid].threads[0].sched_pi_counts, 0,
               sizeof(tasks[child_pid].threads[0].sched_pi_counts));
        tasks[child_pid].threads[0].suspend_count = 0;
        tasks[child_pid].threads[0].suspended_while_blocked = 0;
        tasks[child_pid].threads[0].mutex_blocked_on = (mutex_t *)0;
        tasks[child_pid].threads[0].rq_queued = 0;
        tasks[child_pid].threads[0].rq_prio   = 0;
        tasks[child_pid].threads[0].rq_cpu    = 0;
        tasks[child_pid].threads[0].rq_owner  = (run_queue_t *)0;
        tasks[child_pid].threads[0].rq_next   = (struct thread *)0;
        tasks[child_pid].threads[0].rq_prev   = (struct thread *)0;
    }
    tasks[child_pid].threads[0].previous_mode = 0;  /* KernelMode on slot reuse */
    fault_site_reset_thread(&tasks[child_pid].threads[0]);  /* no stale site marker */
    tasks[child_pid].threads[0].in_system_service = 0;  /* no syscall in flight on a reused slot */
#ifdef KERNEL_TESTS
    thread_utest_cap_reset(&tasks[child_pid].threads[0]);  /* no open capture write on a reused slot */
#endif
    tasks[child_pid].threads[0].kernel_exception_list =
        (struct ki_exception_registration *)0;  /* no stale KI_TRY chain */
    tasks[child_pid].threads[0].kernel_rsp = tasks[child_pid].kernel_rsp;
    tasks[child_pid].threads[0].root_override = 0;
    tasks[child_pid].threads[0].rsp = (uint64_t)sp;
    /* Reset the child main thread's APC state (sets apc_state.process; the
     * child does NOT inherit the parent's APC queues). */
    {
        uint64_t af;
        spin_lock_irqsave(&tasks[child_pid].threads[0].apc_lock, &af);
        apc_thread_init(&tasks[child_pid].threads[0].apc_state, &tasks[child_pid]);
        tasks[child_pid].threads[0].kernel_apc_disable  = 0;
        tasks[child_pid].threads[0].special_apc_disable = 0;
        spin_unlock_irqrestore(&tasks[child_pid].threads[0].apc_lock, af);
    }
    {
        struct thread *caller_th = thread_current();
        if (caller_th && caller_th->user_stack_va != 0) {
            tasks[child_pid].threads[0].user_stack_va    = caller_th->user_stack_va;
            tasks[child_pid].threads[0].user_stack_pages = caller_th->user_stack_pages;
            tasks[child_pid].user_stack_base             = (uint8_t *)caller_th->user_stack_va;
        } else {
            tasks[child_pid].threads[0].user_stack_va    = 0;
            tasks[child_pid].threads[0].user_stack_pages = 0;
            tasks[child_pid].user_stack_base             = tasks[parent_pid_val].user_stack_base;
        }
    }
    tasks[child_pid].name = tasks[parent_pid_val].name;
    /* Inherit output-capture ownership unchanged: a fork()'d descendant's
     * writes belong to the same test binary as its parent, not to a new
     * owner of its own (the opposite of the self-report reset above --
     * see task_utest_capture_inherit in task.h). */
    TASK_UTEST_CAPTURE_INHERIT(&tasks[child_pid], &tasks[parent_pid_val]);
    /* Child inherits the parent's cwd (snapshot the parent under its lock). */
    {
        char parent_cwd[TASK_CWD_MAX];
        task_get_cwd(&tasks[parent_pid_val], parent_cwd, sizeof(parent_cwd));
        task_set_cwd(&tasks[child_pid], parent_cwd[0] ? parent_cwd : "C:\\");
    }
    tasks[child_pid].parent_pid = parent_pid_val;
    tasks[child_pid].exit_status = 0;
    tasks[child_pid].wait_pid = -1;
    tasks[child_pid].exec_pending = 0;
    /* NOT inherited: the parked stack belongs to the PARENT's address space and
     * the parent will reclaim it. A child that copied the pointer would free a
     * stack its parent is still scheduled on. */
    tasks[child_pid].stack_pending_free = (uint8_t *)0;
    {
        uint64_t step_irq = local_irq_save();
        int htrc = ob_handle_table_init(&tasks[child_pid].handle_table);
        if (htrc == 0 && thread_current())
            thread_current()->create_txn.ht_inited = 1u;
        local_irq_restore(step_irq);
        if (htrc != 0) {
            klog(LOG_ERROR, "sched", "task_fork: handle table init failed");
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }
    /* PEB, TEBs and TLS are pages of the copy, at the parent's addresses; the
     * section views are not copied. */
    tasks[child_pid].next_section_view_va = 0;
    tasks[child_pid].peb = tasks[parent_pid_val].peb;
    tasks[child_pid].teb = tasks[parent_pid_val].teb;
    tasks[child_pid].kernel_gs_base = caller->kernel_gs_base;
    tasks[child_pid].threads[0].teb = caller->teb;
    tasks[child_pid].threads[0].kernel_gs_base = caller->kernel_gs_base;
    fork_teb_owner(root, tasks[child_pid].teb, child_pid);
    fork_teb_owner(root, caller->teb, child_pid);
    {
        uint64_t tf;
        uint32_t w;

        spin_lock_irqsave(&tls_lock, &tf);
        tasks[child_pid].tls_bitmap = tasks[parent_pid_val].tls_bitmap;
        for (w = 0; w < TLS_EXPANSION_BITMAP_WORDS; w++)
            tasks[child_pid].tls_expansion_bitmap[w] = tasks[parent_pid_val].tls_expansion_bitmap[w];
        tasks[child_pid].tls_expansion_allocated = tasks[parent_pid_val].tls_expansion_allocated;
        spin_unlock_irqrestore(&tls_lock, tf);
    }

    /* Attach the inherited filter (and clear any stale slot pointer) BEFORE
     * num_tasks++ publishes the child to the scheduler. Otherwise a timer
     * preemption between publication and a later attach could run a fork child
     * with syscall_filter == NULL -- an unfiltered escape from a filtered
     * parent. Fail-closed inheritance must hold before the child is
     * schedulable. */
    tasks[child_pid].syscall_filter = (struct syscall_filter *)0;
    tasks[child_pid].syscall_filter_counted = 0;
    if (inherited_filter) {
        uint64_t step_irq = local_irq_save();
        syscall_filter_attach(&tasks[child_pid], inherited_filter);
        if (thread_current()) {
            thread_current()->create_txn.filter_attached = 1u;
            thread_current()->create_txn.filter = (void *)0;
        }
        local_irq_restore(step_irq);
    }

    /* Primary token slot: explicit assignment doubles as the stale-slot reset
     * (a prior tenant's token pointer must never survive into a reused slot).
     * Set before num_tasks++ so the child is never published token-less. The
     * child now owns the dup's refcount. Fresh main thread must likewise not
     * inherit a prior tenant's impersonation token. */
    tasks[child_pid].token = inherited_token;
    tasks[child_pid].threads[0].impersonation_token = (void *)0;
    tasks[child_pid].threads[0].pledge_pending = 0;  /* no stale provenance into a fork child */
    thread_free_xsave(&tasks[child_pid].threads[0]); /* clean FPU/PKRU before fork inheritance */

    /* Snapshot the ACTUAL calling thread's live FPU/SIMD + PKRU state into the
     * child's main thread (a secondary thread may call SYS_FORK). Keep IRQs
     * masked across allocation and ownership publication (matching adjacent
     * create_txn steps) so cancellation can never strand an unrecorded run. */
    {
        struct thread *caller_thr = &tasks[parent_pid_val].threads[current_thread];
        int pku_on;
        int caller_used_fpu;
        int alloc_failed = 0;
        uint64_t fpu_irq = local_irq_save();

        pku_on = fpu_pku_active();
        /* Capture caller's live PKRU + XSAVE state once (no redundant RDPKRU). */
        fpu_save_thread(caller_thr, pku_on);
        tasks[child_pid].threads[0].pkru = caller_thr->pkru;
        caller_used_fpu = (caller_thr->fpu_used && caller_thr->xsave_area != (void *)0);
        if (caller_used_fpu) {
            /* Allocate raw buffer without redundant zero/default pass; overwrite
             * directly from caller's snapshot and zero only any unmatched tail. */
            if (thread_alloc_xsave_raw(&tasks[child_pid].threads[0]) != 0) {
                alloc_failed = 1;
            } else {
                const uint8_t *src = (const uint8_t *)caller_thr->xsave_area;
                uint8_t *dst = (uint8_t *)tasks[child_pid].threads[0].xsave_area;
                uint32_t child_bytes = tasks[child_pid].threads[0].xsave_pages * 4096u;
                uint32_t copy_bytes = caller_thr->xsave_pages * 4096u;
                uint32_t bi;

                if (copy_bytes > child_bytes)
                    copy_bytes = child_bytes;
                for (bi = 0; bi < copy_bytes; bi++)
                    dst[bi] = src[bi];
                for (; bi < child_bytes; bi++)
                    dst[bi] = 0;
                tasks[child_pid].threads[0].fpu_used = 1u;
            }
        }
        local_irq_restore(fpu_irq);

        if (alloc_failed) {
            klog(LOG_ERROR, "sched",
                 "task_fork: cannot allocate XSAVE area for child PID %u",
                 (uint64_t)child_pid);
            task_abort_create_txn(thread_current());
            TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);
            return -1;
        }
    }

    /* Inherit the parent's mitigation policy from the single fork snapshot,
     * committed before num_tasks++ publishes the child so it can never run with
     * weaker mitigations than its parent (monotonic-restriction inheritance). */
    tasks[child_pid].mitigation_flags = parent_mit;

    /* SearchPathW ordering policy is NOT inherited: a fork child resets to the
     * safe default (0). Unlike the monotonic mitigation mask above, search_path_mode
     * can express an UNSAFE CWD-first ordering (BASE_SEARCH_PATH_DISABLE_SAFE_SEARCHMODE),
     * and inheriting that would silently downgrade the child's DLL-search security. */
    tasks[child_pid].search_path_mode = 0;

    /* Fresh accounting for the child: its own times/I/O/ctxsw start at zero and
     * CreateTime is stamped at fork (a fork child is a distinct process, not a
     * continuation of the parent's accounting). Before num_tasks++ publishes it. */
    task_init_accounting(&tasks[child_pid]);
    task_rlimit_inherit(&tasks[child_pid], &tasks[parent_pid_val]); /* rlimits inherited across fork */

    /* Register forked process and main thread with Object Manager BEFORE
     * task_publish_slot() makes the PID visible to NtOpenProcess. */
    {
        uint64_t step_irq = local_irq_save();
        ob_process_create(&tasks[child_pid]);
        if (thread_current())
            thread_current()->create_txn.ob_proc_registered = 1u;
        local_irq_restore(step_irq);
    }
    {
        uint64_t step_irq = local_irq_save();
        ob_thread_create(&tasks[child_pid].threads[0], child_pid);
        if (thread_current())
            thread_current()->create_txn.ob_thr_registered = 1u;
        local_irq_restore(step_irq);
    }

    /* Publish the completed fork slot atomically under slot + job-control locks. */
    task_publish_slot(child_pid, parent_pid_val);

    /* Enqueue forked child on the O(1) priority run queue after publication. */
    sched_enqueue_thread(&tasks[child_pid].threads[0]);

    /* Reap-interlock release, and it belongs HERE rather than beside
     * num_tasks++ above. Publication makes the child FINDABLE; it does not
     * make the constructor finished. The two Object Manager registrations
     * immediately above still read tasks[child_pid] (its pid, and its main
     * thread's id), so a reap that treated publication as completion could
     * observe an empty drain, terminate the child and run task_cleanup on it
     * while this CPU was still inside those calls -- a use-after-cleanup that
     * has nothing to do with the census the interlock was built for. Holding
     * the registration until every access to the child's slot is behind us
     * makes the drain mean "no constructor is running", which is the property
     * the reap actually needs. */
    TASK_UTEST_FORK_DONE(parent_pid_val, fork_registered);

    klog(LOG_DEBUG, "sched", "PID %u forked -> child PID %u",
           (uint64_t)parent_pid_val, (uint64_t)child_pid);

    /* Parent gets child_pid as return value */
    return (int)child_pid;
}

/* The parent's memory is held first: the child gets it as it was at one
 * moment, and nothing after may yield (the child's slot is not published). */
int task_fork(struct interrupt_frame *frame)
{
    struct vm_space *memory = user_vm_hold(tasks[current_task].cr3);
    int pid = task_fork_held(frame, memory);

    user_vm_drop(memory);
    return pid;
}

/* ---- PEB / RTL_USER_PROCESS_PARAMETERS allocation ----------------------- */

/* Fixed user-mode addresses (matches Windows x64 defaults) */
#define PEB_USER_ADDR   0x7FFDE000ULL
#define RTLPP_USER_ADDR 0x7FFDD000ULL  /* RTL_USER_PROCESS_PARAMETERS page */
#define ENV_USER_ADDR   0x7FFDC000ULL  /* Environment block page */


/* A UNICODE_STRING over the UTF-8 string `s`, written as UTF-16 at *buf_pos
 * with its NUL and never past `end`; *buf_pos moves past it. A string that does
 * not fit is left empty, never cut into another one. UTF-16 never needs more
 * units than UTF-8 has bytes, so a budget of one unit per byte always fits. */
void peb_build_ustr(UNICODE_STRING *us, uint16_t **buf_pos,
                           const uint16_t *end, const char *s)
{
    uint16_t *start = *buf_pos;
    uint32_t len, cap;
    int units;

    for (len = 0; s[len]; len++)
        ;
    cap = (end > start) ? (uint32_t)(end - start) : 0u;
    if (cap == 0u) {
        us->Length = 0;
        us->MaximumLength = 0;
        us->_pad = 0;
        us->Buffer = (uint16_t *)0;
        return;
    }
    units = nt_utf8_to_wname(s, len, start, cap - 1u);
    if (units < 0)
        units = 0;
    start[units] = 0;  /* NUL terminator */
    *buf_pos = start + units + 1;
    uint32_t byte_len = (uint32_t)units * 2u;
    us->Length = (uint16_t)byte_len;
    us->MaximumLength = (uint16_t)(byte_len + 2);
    us->_pad = 0;
    us->Buffer = start;
}

/* The command line and the current directory of a process's parameters, from
 * *buf_pos up to `end`. The directory always fits after the line: the line
 * may take only the units left once the directory's units and both NULs are
 * set aside. The line is argv as Windows quotes it (`fallback` only when there
 * is no argv), built in UTF-8 and cut between characters where its UTF-16
 * fills that room. Its buffer is the smaller of what the quoted argv can take
 * (each byte at most twice, a backslash before a quote, plus quotes and a
 * space per argument) and three bytes a unit of room, since a UTF-16 unit is
 * at most three UTF-8 bytes: a kmalloc up to 4 KB, a run of pages above.
 * Returns -1, building nothing, when that buffer cannot be had: a process is
 * never started with its arguments silently replaced by its image name. */
int peb_build_cmdline_cwd(RTL_USER_PROCESS_PARAMETERS *pp, uint16_t **buf_pos, const uint16_t *end,
                          int argc, const char *const *argv, const char *fallback, const char *cwd)
{
    const char *cl = fallback;
    char *line = (char *)0;
    uint64_t pages = 0;
    uint32_t cwd_len = 0, avail;

    while (cwd[cwd_len])
        cwd_len++;
    avail = (end > *buf_pos) ? (uint32_t)(end - *buf_pos) : 0u;
    {
        uint32_t keep = nt_utf8_units(cwd, cwd_len) + 2u;

        avail = (avail > keep) ? avail - keep : 0u;
    }
    if (avail > 0u && argv && argc > 0) {
        /* The whole line, or as much of it as `avail` units can show, and its
         * NUL. A unit is at most three bytes of UTF-8, so `avail` units end
         * within avail * 3 bytes; three more finish the scalar that crosses
         * that point, so the fit below drops it whole instead of reading its
         * cut bytes as a replacement character. Counting stops there. */
        uint32_t room = avail * 3u + 3u;
        uint64_t need = argv_cmdline_len(argc, argv, room) + 1u;
        uint32_t bcap, clen;

        bcap = (need < (uint64_t)room + 1u) ? (uint32_t)need : room + 1u;
        if (bcap <= 4096u) {
            line = (char *)kmalloc(bcap);
        } else {
            pages = (bcap + 4095u) / 4096u;
            line = (char *)pmm_alloc_run(pages);
        }
        if (!line)
            return -1;
        /* A cut line returns bcap and holds bcap - 1 bytes. */
        clen = argv_to_cmdline(argc, argv, line, bcap);
        if (clen >= bcap)
            clen = bcap - 1u;
        line[nt_utf8_fit_units(line, clen, avail)] = '\0';
        cl = line;
    }
    if (cl && cl[0])
        peb_build_ustr(&pp->CommandLine, buf_pos, end, cl);
    if (line) {
        if (pages)
            pmm_free_run(line, pages);
        else
            kfree(line);
    }
    peb_build_ustr(&pp->CurrentDirectoryDosPath, buf_pos, end, cwd);
    return 0;
}

/* Allocate and populate PEB + RTL_USER_PROCESS_PARAMETERS for the running
 * user task. Returns PEB pointer (user-space address) or NULL on failure. */
static PEB *peb_alloc_for_task(uint32_t pid, uintptr_t image_base,
                                const char *name)
{
    char cwd_snap[TASK_CWD_MAX];
    uintptr_t peb_phys, rtlpp_phys, env_phys;

    /* Snapshot the task's cwd so the PEB CurrentDirectory matches task->cwd
     * (kept coherent under cwd_lock; the two must never diverge). */
    if (pid < TASK_MAX)
        task_get_cwd(&tasks[pid], cwd_snap, sizeof(cwd_snap));
    else
        cwd_snap[0] = '\0';
    if (!cwd_snap[0]) {
        cwd_snap[0] = 'C'; cwd_snap[1] = ':'; cwd_snap[2] = '\\'; cwd_snap[3] = '\0';
    }
    PEB *peb;
    RTL_USER_PROCESS_PARAMETERS *pp;
    uint16_t *env;

    /* Allocate physical pages. Bracketed as FAULT_SITE_PEB_FRAMES so a
     * ring-3 test can fail THIS post-load allocation by name; an ordinal
     * PMM countdown cannot reach it reliably because the frame count on the
     * exec path ahead of it drifts with unrelated changes. */
    {
        uint32_t fs_saved = fault_site_enter(FAULT_SITE_PEB_FRAMES);
        peb_phys = pmm_alloc_frame();
        rtlpp_phys = pmm_alloc_frame();
        env_phys = pmm_alloc_frame();
        fault_site_restore(fs_saved);
    }
    /* Map them, zeroed, as the process's own. A frame that no page table took
     * is still ours to free; a mapped one goes with the process's root. */
    {
        const uintptr_t va[3] = { PEB_USER_ADDR, RTLPP_USER_ADDR, ENV_USER_ADDR };
        const uintptr_t frame[3] = { peb_phys, rtlpp_phys, env_phys };
        uint32_t i;
        int failed = !peb_phys || !rtlpp_phys || !env_phys;

        for (i = 0; i < 3; i++) {
            if (!failed)
                failed = vmm_map_user_page(tasks[pid].cr3, va[i], frame[i]) != 0;
            if (failed && frame[i])
                pmm_free_frame(frame[i]);
        }
        if (failed)
            return (PEB *)0;
    }
    peb = (PEB *)PEB_USER_ADDR;
    pp = (RTL_USER_PROCESS_PARAMETERS *)RTLPP_USER_ADDR;
    env = (uint16_t *)ENV_USER_ADDR;

    /* ---- Populate PEB ---- */
    peb->BeingDebugged = 0;
    peb->ImageBaseAddress = (void *)image_base;
    peb->ProcessParameters = pp;
    peb->OSMajorVersion = 10;
    peb->OSMinorVersion = 0;
    peb->OSBuildNumber = 22621;    /* Windows 11 22H2 */
    peb->OSPlatformId = 2;        /* VER_PLATFORM_WIN32_NT */
    /* ACTIVE processors, so the live online count (TODO-10 S21). A process
     * sizes its thread pool from this field, so reporting a CPU that has
     * parked over-subscribes a core that is gone -- acpi_get_cpu_count() is
     * the MADT enumeration and never moves. */
    peb->NumberOfProcessors = smp_cpu_count();

    /* ---- Populate RTL_USER_PROCESS_PARAMETERS ---- */
    pp->MaximumLength = sizeof(RTL_USER_PROCESS_PARAMETERS);
    pp->Length = sizeof(RTL_USER_PROCESS_PARAMETERS);

    /* Build UNICODE_STRING fields in the RTLPP page after the struct */
    {
        uint16_t *buf = (uint16_t *)((uint8_t *)pp +
                         sizeof(RTL_USER_PROCESS_PARAMETERS));
        const uint16_t *rtlpp_end = (const uint16_t *)((uint8_t *)pp + 4096);

        /* ImagePathName */
        if (name && name[0])
            peb_build_ustr(&pp->ImagePathName, &buf, rtlpp_end, name);

        /* CommandLine from task->argv (the image name without one), then the
         * CurrentDirectory, both in the page's remaining units. */
        if (peb_build_cmdline_cwd(pp, &buf, rtlpp_end,
                                  (pid < TASK_MAX) ? tasks[pid].argc : 0,
                                  (pid < TASK_MAX) ? (const char *const *)tasks[pid].argv
                                                   : (const char *const *)0,
                                  name, cwd_snap) != 0)
            return (PEB *)0;   /* the mapped pages go with the process's root */
    }

    /* Standard handles: INVALID for now (wires real console handles) */
    pp->StandardInput = UHANDLE_INVALID;
    pp->StandardOutput = UHANDLE_INVALID;
    pp->StandardError = UHANDLE_INVALID;

    /* ---- Environment block ---- */
    pp->Environment = (void *)ENV_USER_ADDR;
    {
        uint16_t *ep = env;
        /* PATH=C:\Impossible\System32\ */
        const char *path = "PATH=C:\\Impossible\\System32\\";
        while (*path)
            *ep++ = (uint16_t)(uint8_t)*path++;
        *ep++ = 0;  /* terminate this variable */
        /* SystemRoot=C:\Impossible */
        const char *sysroot = "SystemRoot=C:\\Impossible";
        while (*sysroot)
            *ep++ = (uint16_t)(uint8_t)*sysroot++;
        *ep++ = 0;
        /* Double-NUL terminates the block */
        *ep++ = 0;
    }

    /* ---- PEB Ldr -- minimal module list with main executable ----
     * Place PEB_LDR_DATA + LDR_DATA_TABLE_ENTRY in the PEB page after
     * the PEB struct (offset 0x240+). Plenty of room in the 4 KB page. */
    {
        PEB_LDR_DATA *ldr = (PEB_LDR_DATA *)((uint8_t *)peb + 0x800);
        LDR_DATA_TABLE_ENTRY *mod = (LDR_DATA_TABLE_ENTRY *)(
            (uint8_t *)ldr + sizeof(PEB_LDR_DATA));
        uint16_t *str_buf = (uint16_t *)(
            (uint8_t *)mod + sizeof(LDR_DATA_TABLE_ENTRY));
        const uint16_t *peb_end = (const uint16_t *)((uint8_t *)peb + 4096);

        /* Zero both structs */
        {
            uint8_t *p = (uint8_t *)ldr;
            uint32_t i;
            uint32_t total = sizeof(PEB_LDR_DATA) +
                             sizeof(LDR_DATA_TABLE_ENTRY);
            for (i = 0; i < total; i++) p[i] = 0;
        }

        /* PEB_LDR_DATA */
        ldr->Length = sizeof(PEB_LDR_DATA);
        ldr->Initialized = 1;

        /* Self-referencing list heads (empty list = Flink/Blink → self) */
        ldr->InLoadOrderModuleList.Flink = &ldr->InLoadOrderModuleList;
        ldr->InLoadOrderModuleList.Blink = &ldr->InLoadOrderModuleList;
        ldr->InMemoryOrderModuleList.Flink = &ldr->InMemoryOrderModuleList;
        ldr->InMemoryOrderModuleList.Blink = &ldr->InMemoryOrderModuleList;
        ldr->InInitializationOrderModuleList.Flink =
            &ldr->InInitializationOrderModuleList;
        ldr->InInitializationOrderModuleList.Blink =
            &ldr->InInitializationOrderModuleList;

        /* LDR_DATA_TABLE_ENTRY for main executable */
        mod->DllBase = (void *)image_base;
        mod->EntryPoint = (void *)image_base;  /* _start */
        mod->SizeOfImage = 0x20000;  /* approximate; refined by PE loader */
        mod->Flags = 0x00004000;     /* LDRP_ENTRY_PROCESSED */
        mod->LoadCount = 1;

        /* Build FullDllName and BaseDllName UNICODE_STRINGs */
        peb_build_ustr(&mod->FullDllName, &str_buf, peb_end, name ? name : "a.out");
        peb_build_ustr(&mod->BaseDllName, &str_buf, peb_end, name ? name : "a.out");

        /* Insert module into all three lists (single element: circular) */
        mod->InLoadOrderLinks.Flink = &ldr->InLoadOrderModuleList;
        mod->InLoadOrderLinks.Blink = &ldr->InLoadOrderModuleList;
        ldr->InLoadOrderModuleList.Flink = &mod->InLoadOrderLinks;
        ldr->InLoadOrderModuleList.Blink = &mod->InLoadOrderLinks;

        mod->InMemoryOrderLinks.Flink = &ldr->InMemoryOrderModuleList;
        mod->InMemoryOrderLinks.Blink = &ldr->InMemoryOrderModuleList;
        ldr->InMemoryOrderModuleList.Flink = &mod->InMemoryOrderLinks;
        ldr->InMemoryOrderModuleList.Blink = &mod->InMemoryOrderLinks;

        mod->InInitializationOrderLinks.Flink =
            &ldr->InInitializationOrderModuleList;
        mod->InInitializationOrderLinks.Blink =
            &ldr->InInitializationOrderModuleList;
        ldr->InInitializationOrderModuleList.Flink =
            &mod->InInitializationOrderLinks;
        ldr->InInitializationOrderModuleList.Blink =
            &mod->InInitializationOrderLinks;

        /* Wire PEB->Ldr */
        peb->Ldr = ldr;
    }

    return peb;
}

/* ---- TEB allocation ----------------------------------------------------- */

/* Base address for TEB pages -- one page per thread, growing downward */
#define TEB_USER_BASE   0x7FFDB000ULL  /* below env block at 0x7FFDC000 */
#define TEB_BYTES       ((sizeof(TEB) + 4095u) & ~(uintptr_t)4095u)
#define TEB_PAGES       (TEB_BYTES / 4096u)
_Static_assert(TLS_EXPANSION_VA_BASE - USER_THREAD_STACK_BASE >= THREAD_MAX * TEB_BYTES,
               "every thread's TEB fits between the thread stacks and the TLS expansion pages");
#define TLS_EXPANSION_PAGES    2  /* 8 KiB = 1024 slots x 8 bytes */

/* Allocate and populate a TEB for a thread of the running user task, at the
 * first TEB address nothing is mapped at: a forked child keeps the TEB of the
 * thread it was forked from, so a thread id does not name a free address.
 * Returns TEB pointer (user-space address) or NULL on failure. */
static TEB *teb_alloc_for_task(uint32_t pid, uint32_t tid,
                                uintptr_t user_stack_base_addr,
                                uint32_t user_stack_size,
                                void *peb_addr)
{
    const uintptr_t tls_end = TLS_EXPANSION_VA_BASE + TLS_EXPANSION_PAGES * 4096u;
    uintptr_t teb_virt = vmm_user_free_below(tasks[pid].cr3, tls_end, TEB_USER_BASE + 4096u, TEB_BYTES);
    uint32_t i;
    TEB *teb;

    if (!teb_virt)
        teb_virt = vmm_user_free_below(tasks[pid].cr3, USER_THREAD_STACK_BASE, TLS_EXPANSION_VA_BASE, TEB_BYTES);
    if (!teb_virt)
        return (TEB *)0;
    for (i = 0; i < TEB_PAGES; i++) {
        uintptr_t frame = pmm_alloc_frame();

        if (frame)
            memset(mm_phys_to_hhdm(frame), 0, 4096u);
        if (!frame || vmm_map_user_leaf(tasks[pid].cr3, teb_virt + i * 4096u, frame,
                                        VMM_USER_RW | VMM_FLAG_NX | VMM_FLAG_PAGE_OWNED) != 0) {
            if (frame)
                pmm_free_frame(frame);
            vmm_unmap_user_range(tasks[pid].cr3, teb_virt, i);
            return (TEB *)0;
        }
    }
    teb = (TEB *)teb_virt;

    /* NT_TIB */
    teb->NtTib.Self = &teb->NtTib;        /* gs:[0x30] → TEB self-pointer */
    teb->NtTib.StackBase = (void *)(user_stack_base_addr + user_stack_size);
    teb->NtTib.StackLimit = (void *)user_stack_base_addr;
    teb->NtTib.ExceptionList = (void *)0xFFFFFFFFFFFFFFFFULL; /* no SEH */

    /* ClientId */
    teb->ClientId.UniqueProcess = (uint64_t)pid;
    teb->ClientId.UniqueThread = (uint64_t)tid;

    /* PEB pointer -- gs:[0x60] */
    teb->ProcessEnvironmentBlock = (struct peb *)peb_addr;

    /* LastErrorValue -- gs:[0x68] */
    teb->LastErrorValue = 0;

    return teb;
}

/* SINGLE SOURCE OF TRUTH for the task_exec initial-stack auxv vector. `X(type,
 * value)` -- the value expressions reference frame-builder locals and are only
 * evaluated where the list is expanded for emission (EXEC_AUXV_ENTRIES(AUXV_EMIT)
 * in task_exec). EXEC_AUXV_PAIRS is derived by counting this SAME list, so adding
 * or removing an entry changes both the emitted frame AND the pair count -- they
 * cannot drift. The _Static_assert then ties ARGV_FRAME_RESERVE (the builder's
 * fixed overhead: AT_RANDOM 16 + auxv EXEC_AUXV_PAIRS*16 + envp NULL 8) to that
 * count, so touching the auxv list without reconciling the argv fit-check reserve
 * fails the BUILD. */
#define EXEC_AUXV_ENTRIES(X) \
    X(AT_PHDR,   phdr_vaddr)     \
    X(AT_PHENT,  phent)          \
    X(AT_PHNUM,  phnum)          \
    X(AT_PAGESZ, 4096)           \
    X(AT_BASE,   0)              \
    X(AT_FLAGS,  0)              \
    X(AT_ENTRY,  entry)          \
    X(AT_UID,    0)              \
    X(AT_EUID,   0)              \
    X(AT_GID,    0)              \
    X(AT_EGID,   0)              \
    X(AT_SECURE, 0)              \
    X(AT_RANDOM, at_random_addr) \
    X(AT_HWCAP,  hwcap)          \
    X(AT_HWCAP2, 0)              \
    X(AT_NULL,   0)
#define EXEC_AUXV_COUNT_ONE(t, v) + 1u
#define EXEC_AUXV_PAIRS (0u EXEC_AUXV_ENTRIES(EXEC_AUXV_COUNT_ONE))
_Static_assert(EXEC_AUXV_PAIRS * 16u + 24u == ARGV_FRAME_RESERVE,
               "ARGV_FRAME_RESERVE must equal the exec auxv fixed overhead "
               "(AT_RANDOM 16 + auxv EXEC_AUXV_PAIRS*16 + envp NULL 8)");

/* Free a task-level kernel stack, whichever allocator produced it.
 *
 * stack_base may have come from EITHER allocator depending on the task's
 * history:
 *   - task_create:      pmm_alloc_contiguous(N+1) with guard page below
 *                       (stack_base = guard_base + 4096)
 *   - task_exec:        replaces with the same PMM+guard pattern
 * Calling kfree on a PMM pointer dereferences ptr - HEADER_SIZE as a struct
 * block_header (garbage), then walks coalesce_free_blocks which can corrupt
 * the heap free-list and hang; heap_owns() picks the right one. On the PMM
 * branch the guard MUST be uninstalled BEFORE the frames go back: the install
 * cleared the direct-map PTE for that VA, so handing the frame to PMM
 * without restoring the PTE faults the next allocator that writes it
 * (discovered 2026-04-20 via Boot Tests: #PF write at CR2=guard_phys, RIP in
 * zero_page).
 *
 * Extracted from task_cleanup so the exec stack-reclamation paths free by the
 * same rules -- a second copy of this logic is exactly how the 2026-04-20 bug
 * would come back. */
/* Guard-table capacity, the ONE place every guard the kernel can hold at once
 * is counted. A full table is not a soft failure: installs refuse, and every
 * stack producer refuses with them.
 *
 * Per task: the guard under its kernel stack, a second under the stack a task
 * mid-exec has parked (task.stack_pending_free), and one under each other
 * thread's stack -- kthread_create and uthread_create both take theirs from
 * kstack_alloc -- so at most TASK_MAX * (THREAD_MAX + 2).
 *
 * Fixed: per CPU, the three IST stacks (#DF, NMI, MCE); per AP its kernel
 * stack; the BSP entry stack; the loader's boot stack; the heap end; the user
 * ELF range end. Plus GUARD_TEST_HEADROOM for the guards a test suite installs
 * and removes within one test. Each stack guard is one entry: it clears only
 * the direct-map leaf the stack runs on (vmm_install_stack_guard). */
#define GUARD_FIXED_COUNT   ((3u * MAX_CPUS) + (MAX_CPUS - 1u) + 5u)
#define GUARD_TEST_HEADROOM 8u
_Static_assert(VMM_MAX_GUARD_PAGES >=
               (TASK_MAX * (THREAD_MAX + 2)) + GUARD_FIXED_COUNT + GUARD_TEST_HEADROOM,
               "guard table must hold every task and thread stack guard plus the fixed guards");

#ifdef KERNEL_TESTS
/* Test seam: the unit test must exercise THIS function, not a copy of its
 * arithmetic, or a divergence between the two is exactly what it fails to
 * catch. Test-build only -- the release flavor keeps the helper static. */
void task_test_free_kernel_stack(uint8_t *stack_base);
#endif

static void task_free_kernel_stack(uint8_t *stack_base)
{
    /* kstack_free owns the stack from here, one it cannot free yet included. */
    (void)kstack_free((uintptr_t)stack_base, TASK_KSTACK_PAGES);
}

#ifdef KERNEL_TESTS
void task_test_free_kernel_stack(uint8_t *stack_base)
{
    task_free_kernel_stack(stack_base);
}
#endif

/* Abandon an exec that has already passed its commit point.
 *
 * Past the commit point the calling task's address space is gone: exec gave it
 * a fresh one and the loader writes there. Returning -1 to the caller would
 * iretq the task back into an image that no longer exists, which is the defect
 * this exists to remove. So a post-commit failure terminates the task instead.
 *
 * task_exit() is the ONLY correct exit here, not task_death_teardown():
 * task_death_teardown only releases resources, leaving the task marked alive,
 * its waiters unsignalled and its abandoned syscall IRQL raised -- a live task
 * running with a destroyed image. task_exit does the whole transition (thread 0
 * DEAD under apc_lock, APC rundown, TASK_DEAD, teardown, parent signal, IRQL
 * lower) and never returns.
 *
 * The two resources freed first are the ones task_exec owns and has NOT yet
 * published into the task: the replacement kernel stack (nothing is running on
 * it -- the task is still on its old one) and the argv address table. Anything
 * already published is task_exit's to release. */
static int exec_commit_failure(uint32_t pid, const char *why,
                               uint8_t *new_kstack, uint64_t *argv_addrs)
{
    klog(LOG_ERROR, "sched",
         "exec: post-commit failure (%s), terminating PID %u",
         why, (uint64_t)pid);

    if (argv_addrs)
        kfree(argv_addrs);
    task_free_kernel_stack(new_kstack);

    return TASK_EXEC_IMAGE_DESTROYED;
}

_Static_assert(USER_MAIN_STACK_SIZE == USER_STACK_SIZE, "the main stack is a user stack");

/* The address space a program starts in: zeroed pages for the whole image
 * window, the main stack at its top, and the shared system page. The image's
 * are read-write and executable, as the loaders want them; the stack's never
 * execute. A PE, whose image is elsewhere, has the window for its stack to
 * grow down. 0 for no memory. */
static uintptr_t exec_address_space(int is_pe)
{
    uint32_t saved = fault_site_enter(FAULT_SITE_EXEC_PRIVATE_FRAMES);
    uintptr_t root = vmm_create_user_pml4();
    uintptr_t stack_guard = is_pe ? USER_ELF_BASE : USER_IMAGE_END;
    uintptr_t stack_usable = is_pe ? (USER_ELF_BASE + USER_STACK_GUARD_SIZE) : USER_MAIN_STACK_BASE;
    int failed = !root || kusd_map(root) != 0 ||
                 vmm_fill_user_pages(root, USER_ELF_BASE, stack_guard, VMM_USER_RW, NULL, NULL) != 0 ||
                 vmm_fill_user_pages(root, stack_guard, stack_usable, 0ULL, NULL, NULL) != 0 ||
                 vmm_fill_user_pages(root, stack_usable, USER_ELF_END, VMM_USER_RW | VMM_FLAG_NX, NULL, NULL) != 0;

    fault_site_restore(saved);
    if (failed) {
        vmm_destroy_user_pml4(root);
        return 0;
    }
    return root;
}

/* Run the calling task in `root`, 0 for the kernel's. */
static void exec_enter_root(uint32_t pid, uintptr_t root)
{
    uint64_t flags;
    uintptr_t cr3 = root ? root : vmm_get_kernel_cr3();

    flags = local_irq_save();
    tasks[pid].cr3 = root;
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    local_irq_restore(flags);
}

/* Free the address space the calling task has left, with everything the
 * kernel recorded about it. */
static void exec_drop_root(uint32_t pid, uintptr_t left)
{
    uint64_t flags;
    uint32_t i;

    /* Every pointer into the pages about to go. */
    spin_lock_irqsave(&tls_lock, &flags);
    tasks[pid].peb = (void *)0;
    tasks[pid].teb = (void *)0;
    for (i = 0; i < THREAD_MAX; i++) {
        tasks[pid].threads[i].teb = (void *)0;
        tasks[pid].threads[i].user_stack_va = 0;
        tasks[pid].threads[i].user_stack_pages = 0;
    }
    tasks[pid].tls_bitmap = 0;
    for (i = 0; i < TLS_EXPANSION_BITMAP_WORDS; i++)
        tasks[pid].tls_expansion_bitmap[i] = 0;
    tasks[pid].tls_expansion_allocated = 0;
    spin_unlock_irqrestore(&tls_lock, flags);

    vmm_destroy_user_pml4(left);
    ObRundownSectionViews(pid);
}

#ifdef KERNEL_TESTS
uintptr_t task_exec_test_address_space(int is_pe)
{
    return exec_address_space(is_pe);
}

void task_exec_test_replace_root(uintptr_t root)
{
    uint32_t pid = current_task;
    uintptr_t left = tasks[pid].cr3;

    exec_enter_root(pid, root);
    exec_drop_root(pid, left);
}
#endif

/* The exec/thread-entry frame builders below write a 22-qword ring-3 iretq
 * frame through a raw uint64_t *sp, and task_exec_take_pending_frame() hands
 * that same memory back to the ISR stub as a struct interrupt_frame. Pin every
 * index those builders assign by name so a field reorder in idt.h cannot
 * silently retarget rip/rsp/cs/ss -- the failure mode is a ring-3 return to a
 * garbage RIP, which is exactly the class of bug this frame handoff caused on
 * 2026-07-27. sizeof + the individual offsets are asserted in idt.h; these tie
 * the INDICES used here to those offsets. */
_Static_assert(__builtin_offsetof(struct interrupt_frame, int_no)   == 15 * 8,
    "task.c frame builders write int_no at sp[15]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, err_code) == 16 * 8,
    "task.c frame builders write err_code at sp[16]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, rip)      == 17 * 8,
    "task.c frame builders write rip at sp[17]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, cs)       == 18 * 8,
    "task.c frame builders write cs at sp[18]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, rflags)   == 19 * 8,
    "task.c frame builders write rflags at sp[19]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, rsp)      == 20 * 8,
    "task.c frame builders write rsp at sp[20]");
_Static_assert(__builtin_offsetof(struct interrupt_frame, ss)       == 21 * 8,
    "task.c frame builders write ss at sp[21]");

/* ---- Staging-buffer ownership token (see task.h for the contract) ------- */

void task_exec_staging_release(struct task_exec_staging *st)
{
    task_exec_release_fn fn;

    if (!st)
        return;
    fn = st->release;
    if (!fn)
        return;

    /* RUNTIME GUARD for the ordering this whole token exists to enforce.
     *
     * A real release must never happen after publication. Once exec_pending is
     * set the task can be carried into the new image at any moment, so a caller
     * that still owed a free might never run -- which is the leak the token was
     * introduced to close. The unit tests around this helper can only prove its
     * own semantics; they stay green if task_exec's call is deleted or moved
     * below the publication window. This check pins the production ordering
     * instead, and it is deterministic where it matters: with the call removed,
     * SYS_EXEC's own post-call release runs with exec_pending still set (INT
     * 0x80 keeps IF=0, so no tick can have consumed it) and this fires on every
     * exec. LOG_ERROR is surfaced by the test harness and by the smoke test's
     * log-cleanliness gate, so the regression cannot land quietly.
     *
     * Only reached when a release is actually owed: an already-consumed token
     * returned above, which is the normal state of the caller's post-call
     * release on the success path. */
    if (current_task < TASK_MAX &&
        __atomic_load_n(&tasks[current_task].exec_pending, __ATOMIC_ACQUIRE))
        klog(LOG_ERROR, "sched",
             "exec: staging release ran AFTER publication (PID %u) -- the "
             "caller may never run to free it", (uint64_t)current_task);

    /* Clear BEFORE invoking: that ordering is what makes this idempotent, so
     * task_exec's pre-publication release and the caller's own post-call
     * release can both run unconditionally and exactly one of them frees. */
    st->release = (task_exec_release_fn)0;
    fn(st);
}

void task_exec_staging_kfree(struct task_exec_staging *st)
{
    if (st && st->ptr) {
        kfree(st->ptr);
        st->ptr = (void *)0;
    }
}

int task_exec(const uint8_t *data, uint64_t size,
              struct task_exec_staging *staging)
{
    return task_exec_claimed(data, size, staging, (struct exec_ticket *)0);
}

int task_exec_claimed(const uint8_t *data, uint64_t size,
                      struct task_exec_staging *staging, struct exec_ticket *claim)
{
    uint64_t entry;
    int exec_err = 0;
    exec_ticket_t ticket = { (const exec_format_t *)0, -1, 0 };
    uint64_t *sp;
    uint32_t pid = current_task;
    uint8_t *new_kstack;
    /* argv-frame resources are acquired BEFORE the guarded kernel stack (below)
     * so an argv OOM / over-budget rejection returns before any further
     * allocation and never leaks the guard stack. Populated only when the task
     * carries an argv (SYS_EXEC handoff); NULL for kernel-launched binaries. */
    char    **t_argv = (char **)0;
    int       t_argc = 0;
    uint64_t *argv_addrs = (uint64_t *)0;
    int       use_argv = 0;
    /* The new program's address space, complete before the commit point. */
    uintptr_t new_root, old_root;
    const char *fmt_name = (const char *)0;
    uint32_t i;
    /* New thread-0 TEB. Held here from its (fallible) allocation until the
     * publication window wires it into GS -- see the TEB block for why the
     * wiring cannot happen at allocation time. */
    TEB *new_teb = (TEB *)0;

    /* Exec must be called from the main thread (tid 0).  A secondary user
     * thread calling exec would leave stale threads[N].kernel_rsp in the
     * scheduler, causing TSS.rsp0 corruption on switch-in. */
    if (current_thread != 0) {
        klog(LOG_ERROR, "sched",
             "task_exec: rejected from thread %u (must be thread 0)",
             (uint64_t)current_thread);
        return -1;
    }

    /* ---- Pre-commit phase: every fallible step, before any mutation ----
     *
     * Everything below this comment and above the COMMIT POINT can fail and
     * return -1 safely, because the task's image is still intact at that
     * point. Everything after the commit point cannot: a failure there goes
     * through exec_commit_failure() and terminates the task.
     *
     * Reclaim the stack a PREVIOUS exec superseded. Reaching task_exec again
     * proves the task re-entered the kernel on the stack that exec installed,
     * so it is provably no longer on the parked one. Doing it here (rather
     * than at publication) is what bounds the outstanding stale stacks at one
     * per task instead of one per exec. */
    if (tasks[pid].stack_pending_free) {
        task_free_kernel_stack(tasks[pid].stack_pending_free);
        tasks[pid].stack_pending_free = (uint8_t *)0;
    }

    /* The program's other threads run in the address space exec replaces.
     * Ending them is not exec's to do yet, so it is refused while one lives. */
    for (i = 1; i < tasks[pid].num_threads && i < THREAD_MAX; i++) {
        uint32_t st = (uint32_t)tasks[pid].threads[i].state;

        if (st != THREAD_DEAD && st != THREAD_FREE) {
            klog(LOG_WARN, "sched", "task_exec: PID %u: thread %u is still running -- refusing exec",
                 (uint64_t)pid, (uint64_t)i);
            return -1;
        }
    }

    /* A file its format's loader would refuse (a DLL, a malformed PE) is
     * refused here from its bytes alone, before anything is allocated. What
     * the load needs that another load could take (a PE's image record) is
     * claimed with it. A caller that claimed earlier (SYS_EXEC, before it
     * replaced argv) keeps its claim until the load. exec_load_fmt_ticket
     * consumes it; every return before that gives it back. */
    if (!(claim && claim->admitted) && exec_reserve(data, size, &ticket, &exec_err) != 0) {
        klog(LOG_ERROR, "sched", "task_exec: PID %u: %s", (uint64_t)pid,
             exec_err == EBUSY ? "there is no place for the image"
                               : "the file is not a program a loader can start");
        return -1;
    }

    /* Acquire the argv-address table and validate the exact argv frame fits
     * the fixed user stack. When the task carries an argv it MUST be used or
     * the exec fails -- a name-path fallback would leave the stack argv
     * disagreeing with the PEB CommandLine (built from the full argv). Name
     * path (argc=1) applies only when argv is unset. argv is read here on
     * thread 0 with no concurrent task_set_argv, so no environ_lock is
     * needed. */
    t_argv = tasks[pid].argv;
    t_argc = tasks[pid].argc;
    if (t_argv && t_argc > 0) {
        uint32_t need = argv_frame_bytes(t_argc, (const char *const *)t_argv);
        if ((uint32_t)t_argc > ARG_ARGC_MAX ||
            (uint64_t)need + ARGV_FRAME_RESERVE > USER_STACK_SIZE) {
            klog(LOG_ERROR, "sched",
                 "task_exec: argv frame (%u B, argc %d) exceeds user stack",
                 need, t_argc);
            exec_release(&ticket);
            return -1;
        }
        {
            uint32_t fs_saved = fault_site_enter(FAULT_SITE_EXEC_ARGV_TABLE);
            argv_addrs = (uint64_t *)kmalloc((uint32_t)t_argc * sizeof(uint64_t));
            fault_site_restore(fs_saved);
        }
        if (!argv_addrs) {
            klog(LOG_ERROR, "sched",
                 "task_exec: OOM allocating argv address table (argc %d)", t_argc);
            exec_release(&ticket);
            return -1;
        }
        use_argv = 1;
    }

    /* Allocate a FRESH kernel stack with guard page -- we cannot reuse the
     * current one because the calling function (exec_loader_func) is still on
     * it. Allocated pre-commit so an OOM here returns into a task whose image
     * is still its own. */
    new_kstack = task_kstack_alloc();
    if (!new_kstack) {
        /* Pre-commit refusal: the image is still the task's own, so this
         * returns -1 to a caller that can still use it. Past the commit point
         * there is no way to decline an unguarded stack. */
        klog(LOG_WARN, "sched", "task_exec: no guarded replacement kernel stack -- exec refused");
        exec_release(&ticket);
        if (argv_addrs) kfree(argv_addrs);
        return -1;
    }

    const int is_pe = size >= 2 && data[0] == 'M' && data[1] == 'Z';

    new_root = exec_address_space(is_pe);
    if (!new_root) {
        klog(LOG_ERROR, "sched", "task_exec: no memory for the new address space -- exec refused");
        task_free_kernel_stack(new_kstack);
        exec_release(&ticket);
        if (argv_addrs) kfree(argv_addrs);
        return -1;
    }

    /* The load consumes the claim, the caller's own when it brought one. */
    if (claim && claim->fmt) {
        ticket = *claim;
        claim->fmt = (const exec_format_t *)0;
        claim->token = -1;
    }

    /* Load the image into the new address space while the old one stands, so a
     * file its loader refuses, or has no memory for, costs the caller nothing. */
    old_root = tasks[pid].cr3;
    exec_enter_root(pid, new_root);
    entry = exec_load_fmt_ticket(data, size, &ticket, &exec_err, &fmt_name);
    if (entry == 0) {
        klog(LOG_DEBUG, "sched", "exec_load failed (err=%u) -- exec refused", (uint64_t)exec_err);
        exec_enter_root(pid, old_root);
        vmm_destroy_user_pml4(new_root);
        task_free_kernel_stack(new_kstack);
        if (argv_addrs) kfree(argv_addrs);
        return -1;
    }

    /* ================= COMMIT POINT =================
     *
     * The old address space is freed here, so past this line the task cannot
     * be returned to its caller: every failure goes through
     * exec_commit_failure(). Keep new fallible work ABOVE this line. */
    exec_drop_root(pid, old_root);

    /* Which loader took it (a static string), for the launcher's log. */
    tasks[pid].loaded_format = fmt_name;
    /* A test report is per image, and the three task CONSTRUCTORS reset it;
     * exec starts an image too. Without this a task that reported and then
     * exec'd would make the new image's UTEST_END read as a forbidden second
     * submission, and the old image's counts would be reconciled against the
     * new one's exit status. */
    TASK_UTEST_REPORT_RESET(&tasks[pid]);

    /* Mark the process as having exec'd (monotonic). Done under the job-control
     * lock (pgroup_note_exec) so it is mutually EXCLUSIVE with a concurrent
     * setpgid validation -- a parent can never move a child after its exec
     * completes; such a setpgid returns EACCES (POSIX). */
    pgroup_note_exec(&tasks[pid]);

    /* Register module if the loader didn't already (PE registers in pe_load).
     * For ELF/EIF, register the user ELF range. */
    {
        loaded_module_t probe;
        int already_registered = (exec_find_module_by_pc(entry, &probe) == 0);

        if (!already_registered) {
            loaded_module_t mod;
            uint8_t *mp = (uint8_t *)&mod;
            uint32_t mi;
            for (mi = 0; mi < sizeof(mod); mi++) mp[mi] = 0;

            mod.base_address = USER_ELF_BASE;
            mod.size_of_image = USER_IMAGE_END - USER_ELF_BASE;
            mod.entry_point = entry;

            /* Detect format from magic */
            if (size >= 4 && data[0] == 0x7F && data[1] == 'E' &&
                data[2] == 'L' && data[3] == 'F')
                mod.format = EXEC_FMT_ELF;
            else if (size >= 4 && data[0] == 'E' && data[1] == 'I' &&
                     data[2] == 'F' && data[3] == '!')
                mod.format = EXEC_FMT_EIF;

            /* Name: prefer the EIF metadata "name" when the image carries one,
             * else the task name. eif_parse_metadata re-reads the already-
             * validated buffer (pure, no mutation); the image loaded, so the
             * re-parse cannot fail. This gives crash-registry / debugger module
             * lists the binary's declared name. */
            {
                const char *n = tasks[pid].name ? tasks[pid].name : "a.out";
                uint32_t ni = 0;
                eif_metadata_t emeta;
                if (mod.format == EXEC_FMT_EIF &&
                    size >= sizeof(eif_header_t)) {
                    if (eif_parse_metadata(data, size,
                            (const eif_header_t *)data, &emeta) && emeta.name[0])
                        n = emeta.name;
                }
                /* Bound BEFORE the index: the reversed order read n[ni] at
                 * ni == EXEC_MODULE_NAME_MAX - 1 before deciding to stop. */
                while (ni < EXEC_MODULE_NAME_MAX - 1 && n[ni]) {
                    mod.name[ni] = n[ni];
                    ni++;
                }
                mod.name[ni] = 0;
            }

            exec_register_module((process_t *)0, &mod);
        }
    }

    /* The main stack is the top 16 KiB above its 1-page PROT_NONE guard page
     * (and the full window above USER_ELF_BASE + guard for a PE). */
    tasks[pid].user_stack_base = (uint8_t *)(is_pe ? (USER_ELF_BASE + USER_STACK_GUARD_SIZE)
                                                   : USER_MAIN_STACK_BASE);

    /* ---- Build Linux x86-64 initial user stack frame ----
     *
     * Layout (growing downward from user stack top):
     *   [top]      "cmd.exe\0"     program name string data
     *   [top-16]   16 random bytes for AT_RANDOM (stack canary seed)
     *   [...]      auxv pairs (AT_PHDR/PHENT/PHNUM/BASE/FLAGS/UID/EUID/GID/EGID/
     *              SECURE/RANDOM/HWCAP/HWCAP2/PAGESZ/ENTRY/NULL)
     *   [rsp+24]   NULL (envp terminator -- no env on stack)
     *   [rsp+16]   NULL (argv[1] terminator)
     *   [rsp+8]    argv[0] (pointer to program name string)
     *   [rsp+0]    argc (= 1)
     *
     * RSP must be 16-byte aligned BEFORE _start is entered.
     * _start sees argc at [rsp]. Current crt0 ignores argc/argv but this
     * layout is ready for a future crt0 (or glibc/musl) that parses them.
     *
     *: extended auxv carries AT_RANDOM (16-byte stack canary seed),
     * AT_PHDR/PHENT/PHNUM (program headers for dynamic linker),
     * AT_BASE (=0, no interpreter), AT_UID/EUID/GID/EGID (=0), AT_SECURE
     * (=0), AT_HWCAP (raw CPUID 1 EDX), AT_HWCAP2 (=0).
     */
    {
        uint64_t *ustk = (uint64_t *)USER_ELF_END;
        const char *name = tasks[pid].name ? tasks[pid].name : "a.out";
        uint32_t name_len = 0;
        uint64_t user_rsp;
        uint64_t at_random_addr = 0;
        uint64_t phdr_vaddr = 0;
        uint16_t phnum = 0;
        uint16_t phent = 0;
        uint32_t hwcap = 0;
        int is_elf = 0;

        /* Count name length */
        { const char *p = name; while (*p++) name_len++; }

        /* Argument strings at the very top of the user stack. use_argv / argv_addrs
         * were resolved above (before the guard stack) so any argv failure could
         * not leak it. When argv is present it MUST be used (a name-path fallback
         * would disagree with the PEB CommandLine built from the full argv); the
         * name path (argc=1) applies only when argv is unset. argv is read here on
         * thread 0 with no concurrent task_set_argv, so no environ_lock is needed. */
        uint64_t argv0_addr;

        if (use_argv) {
            int ai;
            uint32_t str_qwords = 0;
            /* Push each argv string top-down, recording its user address. */
            for (ai = t_argc - 1; ai >= 0; ai--) {
                const char *s = t_argv[ai] ? t_argv[ai] : "";
                uint32_t slen = 0; while (s[slen]) slen++;
                uint32_t qw = (slen + 1u + 7u) / 8u;
                ustk -= qw;
                { char *dst = (char *)ustk; uint32_t k; for (k = 0; k <= slen; k++) dst[k] = s[k]; }
                argv_addrs[ai] = (uint64_t)ustk;
                str_qwords += qw;
            }
            /* Keep the string area an even qword count so ustk stays 16-aligned
             * (the name path below pushes exactly 2 qwords). */
            if (str_qwords & 1u) { ustk--; *ustk = 0; }
            argv0_addr = argv_addrs[0];
        } else {
            /* String data at very top of stack */
            ustk -= 2;  /* room for string (up to 16 bytes aligned) */
            {
                char *str = (char *)ustk;
                uint32_t i;
                for (i = 0; i <= name_len && i < 15; i++)
                    str[i] = name[i];
                str[i > 0 ? i : 0] = '\0';
            }
            argv0_addr = (uint64_t)ustk;
        }

        /* SysV entry requires &argc 16-byte aligned. Every push below is an even
         * qword count (AT_RANDOM=2, auxv=2*naux) EXCEPT the (argc+3)-qword
         * pointer block, which is odd when argc is even. Pad one qword here
         * (above auxv, an ABI-unspecified region) so argc lands aligned. */
        if (use_argv && !((uint32_t)t_argc & 1u)) { ustk--; *ustk = 0; }

        /*: push 16 random bytes for AT_RANDOM. glibc/musl read exactly
         * 16 bytes from the address pushed in AT_RANDOM as the seed for
         * __stack_chk_guard. Without this, dynamically linked binaries
         * compiled with -fstack-protector use a zero or constant canary,
         * defeating stack overflow protection. */
        ustk -= 2;  /* 2 qwords = 16 bytes */
        csprng_fill((uint8_t *)ustk, 16);
        at_random_addr = (uint64_t)ustk;

        /*: detect ELF and extract program-header metadata for the auxv.
         * Non-ELF formats (PE/EIF) leave phdr_vaddr/phnum/phent at 0 -- the
         * AT_PHDR/PHENT/PHNUM entries are still emitted but with zero values
         * (the loader ignores zero AT_PHDR per Linux ABI). */
        if (size >= 4 && data[0] == 0x7F && data[1] == 'E' &&
            data[2] == 'L' && data[3] == 'F') {
            is_elf = 1;
            (void)elf_extract_phdr_info(data, size,
                                         &phdr_vaddr, &phnum, &phent);
        }

        /*: build AT_HWCAP from raw CPUID leaf 1 EDX. This matches what
         * Linux x86_64 does -- it passes EDX through directly without
         * inventing bit positions. AT_HWCAP2 is set to 0 because the leaf 7
         * mapping has more divergence risk and glibc/musl on x86_64 read
         * CPUID directly for the SIMD bits used by IFUNC dispatch. */
        {
            uint32_t eax, ebx, ecx, edx;
            cpuid_raw(1, 0, &eax, &ebx, &ecx, &edx);
            hwcap = edx;
        }

        /* Emit auxv pairs from the single-source-of-truth EXEC_AUXV_ENTRIES list
         * into a compile-time-sized local array. naux is derived from the SAME
         * list (EXEC_AUXV_PAIRS), so the count, the emission, and the array size
         * can never drift; the file-scope _Static_assert ties ARGV_FRAME_RESERVE
         * to that same count. Adding/removing an entry cannot compile without
         * reconciling the argv stack budget. */
        uint64_t auxv[EXEC_AUXV_PAIRS * 2];
        uint32_t naux = 0;
        #define AUXV_EMIT(t, v) do { \
                auxv[naux*2]   = (uint64_t)(t); \
                auxv[naux*2+1] = (uint64_t)(v); \
                naux++; \
            } while (0);
        EXEC_AUXV_ENTRIES(AUXV_EMIT)
        #undef AUXV_EMIT

        /* Bulk-copy auxv block onto stack. Each pair = 2 qwords. */
        ustk -= naux * 2;
        {
            uint32_t i;
            for (i = 0; i < naux * 2; i++)
                ustk[i] = auxv[i];
        }

        /* Stash auxv pointer in task struct for unit tests to walk */
        tasks[pid].user_auxv = (void *)ustk;
        tasks[pid].user_auxv_pairs = naux;

        /* envp NULL terminator (no env on the ELF stack; env is via the PEB). */
        ustk--;
        *ustk = 0;

        if (use_argv) {
            int ai;
            /* argv[] NULL terminator, then argv[argc-1..0] so argc lands lowest
             * ([rsp]=argc, [rsp+8]=argv[0], ...). */
            ustk--; *ustk = 0;
            for (ai = t_argc - 1; ai >= 0; ai--) {
                ustk--; *ustk = argv_addrs[ai];
            }
            ustk--; *ustk = (uint64_t)t_argc;   /* argc */
            kfree(argv_addrs);
            /* NULL it: every post-commit abort below passes argv_addrs to
             * exec_commit_failure(), which frees it. A stale pointer here
             * would be a double free. */
            argv_addrs = (uint64_t *)0;
        } else {
            /* argv[1] = NULL (terminator) */
            ustk--;
            *ustk = 0;

            /* argv[0] = program name */
            ustk--;
            *ustk = argv0_addr;

            /* argc = 1 */
            ustk--;
            *ustk = 1;
        }

        /* &argc is 16-byte aligned by construction (pads emitted above auxv);
         * the mask is a defensive no-op. */
        user_rsp = (uint64_t)ustk & ~0xFULL;

        /* A PE entry point is a Win64 function, entered as if called: RSP is
         * 8 mod 16 with a return address at [RSP] (Microsoft x64 calling
         * convention, stack alignment). Entered at a 16-aligned RSP, code
         * that keeps 16-byte locals (movaps) faults on its first store. The
         * slot holds 0, so a return from the entry faults rather than runs
         * on. It is below the counted frame, which is a small part of a
         * PE's stack. */
        if (is_pe) {
            user_rsp -= 8u;
            *(uint64_t *)(uintptr_t)user_rsp = 0;
        }

        klog(LOG_INFO, "sched",
             "ELF auxv: AT_RANDOM=0x%x AT_PHDR=0x%x AT_PHNUM=%u AT_HWCAP=0x%x "
             "(%u pairs, %s)",
             at_random_addr, phdr_vaddr, (uint64_t)phnum,
             (uint64_t)hwcap, (uint64_t)naux,
             is_elf ? "ELF" : "non-ELF");

        /* Build kernel interrupt frame */
        sp = (uint64_t *)(new_kstack + TASK_STACK_SIZE);
        sp = (uint64_t *)((uint64_t)sp & ~0xFULL);
        sp -= 22;
        sp[0]  = 0;                                /* r15 */
        sp[1]  = 0;                                /* r14 */
        sp[2]  = 0;                                /* r13 */
        sp[3]  = 0;                                /* r12 */
        sp[4]  = 0;                                /* r11 */
        sp[5]  = 0;                                /* r10 */
        sp[6]  = 0;                                /* r9 */
        sp[7]  = 0;                                /* r8 */
        sp[8]  = 0;                                /* rbp */
        sp[9]  = 0;                                /* rdi */
        sp[10] = 0;                                /* rsi */
        sp[11] = 0;                                /* rdx */
        /* RCX = PEB address (Win64 first arg for ntdll/LdrpInitialize).
         * ELF crt0.asm ignores RCX, so this is safe for both formats.
         * When PE32+ loading lands (TODO-08), ntdll will find PEB in RCX
         * and parse ProcessParameters for argv -- no stack changes needed.
         *
         * Left 0 here and PATCHED at publication, after peb_alloc_for_task().
         * This slot used to snapshot tasks[pid].peb at frame-build time, which
         * is BEFORE the replacement PEB exists -- so a re-exec handed ring 3
         * the previous image's PEB and a first exec handed it 0. */
        sp[12] = 0;                                /* rcx = PEB (patched below) */
        sp[13] = 0;                                /* rbx */
        sp[14] = 0;                                /* rax */
        sp[15] = 0;                                /* int_no */
        sp[16] = 0;                                /* err_code */
        sp[17] = entry;                        /* rip = ELF entry */
        sp[18] = GDT_USER_CODE | 3;                /* cs = user code */
        sp[19] = 0x202;                            /* rflags: IF set */
        sp[20] = user_rsp;                         /* rsp = user stack */
        sp[21] = GDT_USER_DATA | 3;                /* ss = user data */
    }

    /* Allocate PEB in user address space. A NULL PEB means ring 3 would start
     * with RCX == 0 and no ProcessParameters -- fail closed rather than
     * publish a process that faults on its first PEB access. */
    tasks[pid].peb = (void *)peb_alloc_for_task(
        pid, entry, tasks[pid].name);
    if (!tasks[pid].peb)
        return exec_commit_failure(pid, "PEB allocation failed",
                                   new_kstack, argv_addrs);

    /* Allocate TEB for the initial thread (TID 0).
     *
     * The ALLOCATION lands here because it is fallible; the GS WIRING it feeds
     * is deferred to the publication window below, and that split is
     * load-bearing. Priming kernel_gs_base at this point exposes it for the
     * whole remaining stretch before publication: the scheduler's GS save-gate
     * is keyed on exec_pending, which is still clear until then, so on an
     * interrupts-enabled launcher path a tick landing in the gap runs the gate
     * and overwrites the freshly primed TEB pointer with the CURRENT MSR value
     * -- the OUTGOING image's TEB. task_exec_take_pending_frame would then
     * program that stale value and ring 3 would start with another process's
     * TEB in GS. The gate's fail-closed check cannot catch it either: that only
     * fires when the slot is exactly 0, and a stale non-zero TEB passes. */
    {
        uintptr_t ustack = (uintptr_t)tasks[pid].user_stack_base;
        TEB *teb = teb_alloc_for_task(pid, 0, ustack, (uint32_t)(USER_ELF_END - ustack),
                                       tasks[pid].peb);
        if (!teb)
            return exec_commit_failure(pid, "TEB allocation failed",
                                       new_kstack, argv_addrs);
        /* DO NOT publish the TEB here. Both `tasks[pid].teb` and
         * `threads[0].teb` are published together with `kernel_gs_base`
         * inside the local_irq_save window below, gs_base FIRST.
         *
         * WHY (2026-08-02, intermittent 2-CPU boot halt). Publishing the TEB
         * here left a ~120-line window in which the task had a non-NULL TEB
         * and a ZERO kernel_gs_base. The fail-closed guard in the switch path
         * ("ring-3 task N thread M has TEB but kernel_gs_base=0") tests only
         * `teb != NULL && new_gs == 0`; it has no exec_pending exemption, so
         * it fatals on a state task_exec deliberately created. The old comment
         * here argued the early publish was harmless because "exec_pending is
         * still clear, so the save-gates behave exactly as before" -- true for
         * the SAVE-GATES, which do test exec_pending, and false for that guard.
         *
         * `local_irq_save` hid it at -smp 1 by making the window unobservable
         * locally; at -smp 2 the OTHER cpu's scheduler selects this task and
         * sees the half-published pair. Signature: kvm-2cpu halts while
         * kvm-1cpu / tcg-1cpu / tcg-2cpu pass, ~1 leg per 4-8 matrix runs.
         *
         * Priming gs_base HERE instead would reintroduce the bug the window
         * exists to prevent: a tick before the window would let the GS
         * save-gate store the outgoing image's MSR over the primed TEB. So the
         * pair must be published together, inside, and gs_base must go first.
         * `fork` already orders it that way (kernel_gs_base then teb). */
        new_teb = teb;
    }

    if (tasks[pid].peb) {
        PEB *p = (PEB *)tasks[pid].peb;
        klog(LOG_DEBUG, "sched",
             "PID %u: PEB=%p TEB=%p (Win %u.%u.%u, %u CPUs)",
             (uint64_t)pid,
             (uint64_t)(uintptr_t)tasks[pid].peb,
             (uint64_t)(uintptr_t)new_teb,   /* not yet published; see above */
             (uint64_t)p->OSMajorVersion,
             (uint64_t)p->OSMinorVersion,
             (uint64_t)p->OSBuildNumber,
             (uint64_t)p->NumberOfProcessors);
    }
    /* Neither goes into the object namespace: they are user pages, and an
     * object's header sits in the bytes before its body. */
    klog(LOG_DEBUG, "sched", "PID %u -> entry %p",
           (uint64_t)pid, entry);

    /* ---- Release the caller's staging buffer, BEFORE publication ----
     *
     * This is the last point at which the caller is provably still running.
     * The moment the publication below stores exec_pending, a tick may switch
     * this task into the new ring-3 image and the caller's own release never
     * executes -- which is exactly how a successful exec from an
     * interrupts-enabled kernel launcher stranded its buffer.
     *
     * Safe here because everything above has already consumed 'data': the last
     * read is the ELF phdr extraction in the frame builder, and nothing between
     * that point and this one reads it or can fail. Deliberately OUTSIDE the
     * local_irq_save window below, because a reschedule landing HERE is
     * harmless -- exec_pending is still clear, so the save-gates behave exactly
     * as they would for any other preemption of this task, and the frame the
     * gate saves is still the live one. (Not because the release itself needs
     * interrupts enabled: kfree takes its lock with spin_lock_irqsave and
     * pmm_free_frame touches no IRQ state, and on the SYS_EXEC path IF is 0
     * across the whole syscall anyway.) Keeping it out of the window also keeps
     * the interrupt-disabled region to the publication stores alone.
     *
     * Idempotent: the caller calls task_exec_staging_release() again after
     * task_exec returns, which is a no-op once this one has consumed it. On
     * every FAILURE return above, this line is never reached and the caller's
     * post-call release is the one that frees. */
    task_exec_staging_release(staging);

    /* ---- PUBLICATION: the last act of task_exec ----
     *
     * Publishing hands the task over to the scheduler, so it must come after
     * EVERY other write this function makes. The moment exec_pending is set,
     * tasks[pid].rsp names a ring-3 frame the scheduler will happily resume:
     * a switch-in clears exec_pending (task.c:1212 / 1489) and restores that
     * frame, abandoning the rest of task_exec wherever it stood. When the
     * publication sat before the PEB/TEB allocation, a tick in that window
     * entered ring 3 with no TEB and kernel_gs_base == 0, and the remainder of
     * task_exec never ran at all.
     *
     * local_irq_save() rather than KeRaiseIrql(DISPATCH_LEVEL): the tick does not
     * switch a thread at DISPATCH_LEVEL, but lowering again runs DPCs and kernel
     * APCs, and an APC routine may yield. What has to be atomic here is same-CPU
     * interrupt reentry between the rsp write and the exec_pending store: a
     * tick landing between them sees exec_pending == 0 and the save-gate
     * (task.c:1185 / 1419) overwrites tasks[pid].rsp with the old syscall
     * frame, which the store then publishes as if it were the exec frame.
     * local_irq_save/restore is documented for exactly this shape
     * (spinlock.h:123). On the SYS_EXEC path IF is already 0 -- INT 0x80 is an
     * interrupt gate (idt.c:607, type_attr 0xEE) and isr_common_stub never
     * sti's -- so this is belt-and-braces there and load-bearing on the
     * kernel-launcher path (shell_loader.c), which runs in thread context. */
    {
        uint64_t pub_flags = local_irq_save();

        /* Patch RCX now that the replacement PEB exists (see the frame
         * builder above for why this cannot be done at build time). */
        sp[12] = tasks[pid].peb ? (uint64_t)(uintptr_t)tasks[pid].peb : 0;

        /* Wire GS here, not at TEB allocation: swapgs in the ISR path exchanges
         * GS_BASE <-> KERNEL_GS_BASE, so after swapgs on ring-3 return user-mode
         * GS points at the TEB. Doing it inside this window means no tick can
         * land between the store and the exec_pending publication below, which
         * is what previously let the GS save-gate replace the primed TEB with
         * the outgoing image's. Past publication the gate skips this task
         * entirely, so the value is stable from here on. */
        tasks[pid].kernel_gs_base = (uint64_t)(uintptr_t)new_teb;
        tasks[pid].threads[0].kernel_gs_base = tasks[pid].kernel_gs_base;

        /* TEB published AFTER gs_base, with release ordering: the switch-path
         * guard reads teb first and then gs_base, so any cpu that observes a
         * non-NULL TEB is guaranteed to observe the matching gs_base. Ordered
         * stores, not a lock -- the guard is a read-only observer and needs
         * only that the pair never appears half-written. */
        __atomic_store_n(&tasks[pid].threads[0].teb, (void *)new_teb,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&tasks[pid].teb, (void *)new_teb, __ATOMIC_RELEASE);

        /* Park the superseded kernel stack. task_exec's caller is still
         * running on it, so it cannot be freed here; the next task_exec for
         * this task or task_cleanup reclaims it. */
        tasks[pid].stack_pending_free = tasks[pid].stack_base;

        tasks[pid].rsp = (uint64_t)sp;
        tasks[pid].stack_base = new_kstack;
        tasks[pid].kernel_rsp = (uint64_t)(new_kstack + TASK_STACK_SIZE);
        tasks[pid].threads[0].kernel_rsp = tasks[pid].kernel_rsp;
        if (tasks[pid].threads[0].sched_base_prio == (uint8_t)SCHED_PRIO_KERNEL) {
            uint32_t user_nt = sched_prio_to_nt((uint8_t)SCHED_PRIO_USER);
            tasks[pid].threads[0].priority        = user_nt;
            tasks[pid].threads[0].base_priority   = user_nt;
            tasks[pid].threads[0].sched_base_prio = (uint8_t)SCHED_PRIO_USER;
            rq_requeue_priority(&tasks[pid].threads[0], (uint8_t)SCHED_PRIO_USER);
        }
        tasks[pid].exec_pending_tick = uptime();  /* for stuck detection */
        /* Drop and reclaim outgoing FPU/SIMD ownership BEFORE publishing
         * exec_pending and restoring interrupts, so an interrupts-enabled
         * launcher switched into the new image cannot lose the old run. */
        {
            void *old_xsave = tasks[pid].threads[0].xsave_area;
            uint32_t old_xsave_pages = tasks[pid].threads[0].xsave_pages;

            tasks[pid].threads[0].xsave_area = (void *)0;
            tasks[pid].threads[0].xsave_pages = 0;
            tasks[pid].threads[0].fpu_used = 0;
            tasks[pid].threads[0].pkru = THREAD_PKRU_DEFAULT;
            if (old_xsave && old_xsave_pages > 0u) {
                pmm_free_run(old_xsave, old_xsave_pages);
#ifdef KERNEL_TESTS
                __atomic_fetch_sub(&s_test_xsave_live_pages, (uint64_t)old_xsave_pages, __ATOMIC_ACQ_REL);
                __atomic_fetch_add(&s_test_xsave_free_events, 1u, __ATOMIC_ACQ_REL);
#endif
            }
            if (pid == current_task) {
                fpu_set_cr0_ts();
                if (fpu_pku_active())
                    fpu_write_pkru(THREAD_PKRU_DEFAULT);
            }
            /* Release-store LAST, and pairs with the __atomic_load_n ACQUIRE in
             * the scheduler save-gate: any CPU observing exec_pending=1 also sees
             * the iretq frame writes and every field written above it. */
            __atomic_store_n(&tasks[pid].exec_pending, 1u, __ATOMIC_RELEASE);

            local_irq_restore(pub_flags);
        }
    }

    return 0;
}

/* Adopt a pending exec frame on the SYSCALL-RETURN path.
 *
 * task_exec() publishes the new ring-3 iretq frame on a fresh kernel stack and
 * sets exec_pending, expecting the next context switch to adopt it -- which is
 * why the scheduler's save-gate deliberately does NOT overwrite tasks[pid].rsp
 * while the flag is set. That contract holds for the kernel-launcher exec path,
 * whose caller hlt-loops afterwards so a tick is guaranteed to land.
 *
 * SYS_EXEC gets no such guarantee: it runs synchronously on the calling task,
 * and with no tick between task_exec() and the stub's iretq the syscall returns
 * to the PRE-exec RIP. By then exec_load has already written the new binary
 * across the image range, so the task resumes on whatever bytes the new image
 * holds at the old RIP -- arbitrary instructions, then a fault at a nonsense
 * address. Diagnosed 2026-07-27 from a transition-ring dump: PID 13 returned to
 * ring 3 at its pre-exec RIP 0x8003A0 and faulted at 0x62226100202020 with RBP
 * holding ASCII "PIPE-OK" popped off the recycled stack. Deterministic under
 * QEMU 8.2.2 TCG, invisible under 10.2.1 -- purely tick-timing luck, and the
 * sole cause of the red CI unit-test job.
 *
 * Adopting the frame here makes the handoff deterministic instead of
 * timing-dependent. It mirrors the scheduler switch-in work that a same-task
 * return would otherwise skip:
 *   - TSS.rsp0 / per-CPU syscall_rsp0: task_exec moved the task to a new
 *     kernel stack, so the next ring-3 -> ring-0 entry must land on it.
 *   - KERNEL_GS_BASE: task_exec allocated a new TEB for thread 0.
 * CR3 needs no reload -- the fork+exec branch keeps the task's existing
 * per-process PML4, and the launcher branch already loaded the new one inside
 * task_exec. The abandoned kernel stack is left exactly as the tick path
 * leaves it (task_exec already re-pointed stack_base at the new allocation).
 *
 * Returns the frame pointer the ISR stub should iretq from: the exec frame when
 * one is pending, otherwise the caller's own frame unchanged. */
uint64_t task_exec_take_pending_frame(struct interrupt_frame *frame)
{
    uint32_t pid = current_task;
    uint64_t exec_frame;

    /* ACQUIRE pairs with the RELEASE store in task_exec: observing the flag
     * also observes every iretq-frame write that preceded it. */
    if (!__atomic_load_n(&tasks[pid].exec_pending, __ATOMIC_ACQUIRE))
        return (uint64_t)frame;

    exec_frame = tasks[pid].rsp;
    if (!exec_frame) {
        /* Flag set with no published frame: refuse to iretq from a NULL RSP.
         * Returning the pre-exec frame is still wrong for the task, but it is
         * a recoverable user-mode fault instead of a ring-0 triple fault. */
        klog(LOG_ERROR, "sched",
             "PID %u: exec_pending set with no frame -- keeping pre-exec frame",
             (uint64_t)pid);
        __atomic_store_n(&tasks[pid].exec_pending, 0u, __ATOMIC_RELEASE);
        tasks[pid].exec_pending_tick = 0;
        return (uint64_t)frame;
    }

    /* ARCH: x86-64 -- will move to arch/ with the TSS/MSR HAL. */
    {
        uint64_t krsp = tasks[pid].threads[0].kernel_rsp;
        if (krsp) {
            tss_set_kernel_stack(krsp);
            smp_this_cpu()->syscall_rsp0 = krsp;
        }
    }

    {
        uint64_t new_gs = tasks[pid].threads[0].kernel_gs_base;
        if (new_gs) {
            msr_write(MSR_IA32_KERNEL_GS_BASE, new_gs);
            /* Same readback invariant the scheduler applies: a hypervisor that
             * swallows the write must surface as a named log, not as a silent
             * gs:<off> fault on the new image's first TEB read. */
            {
                uint64_t rb = msr_read(MSR_IA32_KERNEL_GS_BASE);
                if (rb != new_gs)
                    klog(LOG_FATAL, "sched",
                         "MSR_KERNEL_GS_BASE corrupted on exec return: "
                         "wrote=0x%X read=0x%X (task=%u)",
                         new_gs, rb, (uint64_t)pid);
            }
        }
    }

    /* Adoption evidence, on the syscall-return arm of the handoff. Reaching
     * here means the entry guard observed exec_pending set AND a real frame
     * was found, so the frame is being consumed now. Deliberately not marked
     * on the "set with no frame" bail-out above: that path clears the flag
     * and keeps the PRE-exec frame, which is the opposite of an adoption and
     * would report a lost frame as a binary that ran. */
    TASK_UTEST_NOTE_FRAME_ADOPTED_CURSOR(pid);

    /* Ensure the newly exec'd image enters ring 3 with FPU deferred (CR0.TS=1,
     * so its first FP/SIMD instruction traps #NM and loads clean FCW/MXCSR) and
     * default PKRU, even when synchronous SYS_EXEC skips the scheduler. */
    fpu_set_cr0_ts();
    if (fpu_pku_active())
        fpu_write_pkru(tasks[pid].threads[0].pkru);

    /* RELEASE so the next scheduler save-gate sees the cleared flag together
     * with the TSS/MSR updates above, and resumes saving frames normally. */
    __atomic_store_n(&tasks[pid].exec_pending, 0u, __ATOMIC_RELEASE);
    tasks[pid].exec_pending_tick = 0;

    return exec_frame;
}

/* Release the resources reclaimable at the DEAD-transition point, shared by
 * every process death path (see task.h). The caller owns the TASK_DEAD state
 * store; this only does resource release, and each sub-call is idempotent so a
 * double death path never double-frees. Log-free by contract. */
void task_death_teardown(struct task *t)
{
    if (!t)
        return;
    /* Drop the syscall-filter count so a dead-but-unreaped filtered task stops
     * taxing the global dispatch fast path (snapshot memory frees at reap). */
    syscall_filter_task_dead(t);
    /* SEAL the charge gate first: from here no new charge can be admitted
     * against this task, so the detach and the block release below cannot race a
     * charger that would bill blocks being torn down. Sealing does NOT wait for
     * an operation already in flight (one CAS, log-free, safe at elevated IRQL);
     * the reap-time ledger release is what waits. Returns stay legal after the
     * seal -- an obligation for a resource that outlives this task must still be
     * returnable, or everything it charged for would leak. */
    quota_gate_seal(t);
    /* Leave any Job Object cleanly: removes the pid, decrements the active
     * count, drops the membership Ob reference. No-op when unassigned. */
    ob_job_detach_task(t);
    /* Release the process and user quota blocks. Ordered AFTER the job detach
     * so the chain is torn down from the inside out, and idempotent like every
     * other sub-call here (a doubled death path must not double-deref). Any
     * charge still outstanding is released by its owner's own cleanup, which
     * holds its own receipt; dropping these references only ends this task's
     * claim on the blocks, and a block with usage left in it stays alive until
     * that last reference goes. */
    quota_task_teardown(t);
    /* Reap any leaked timer-resolution request so a fast tick this process
     * asked for does not outlive it. No-op when the pid held none. */
    timer_resolution_release_process(t->pid);
    /* Signal the manual-reset process-exit event so finite/multi-object
     * NtWaitForSingleObject / NtWaitForMultipleObjects waiters wake
     * immediately without polling. Safe at elevated IRQL (irqsave lock). */
    event_set(&t->exit_event);
    /* Mark the OB process object dead last, after all death notifications and
     * teardown hooks have completed. process_on_delete never runs task_cleanup
     * synchronously, so dropping the canonical reference cannot interrupt death. */
    ob_process_mark_dead(t->pid);
}

#ifdef KERNEL_TESTS
void task_utest_cap_note_thread_death(struct task *t, struct thread *thr)
{
    struct task *owner;
    uint8_t      fenced;
    uint8_t      expected;

    if (!t || !thr)
        return;
    /* Only an ARMED write is owed an explanation. A thread that never
     * captured, or whose write already settled through capture_end or a
     * budget CUT, has nothing outstanding. */
    /* ACQUIRE, because this is a REMOTE read of a field the owning thread
     * publishes with release, and because the fields it gates -- the write
     * identity and the previous death reason -- are only meaningful behind
     * that edge. A plain read here would also be a data race against the CAS
     * and the release store, which no argument about the benignness of the
     * values can license. */
    if (__atomic_load_n(&thr->utest_cap_state, __ATOMIC_ACQUIRE) !=
        (uint8_t)UTEST_CAP_THREAD_OPEN)
        return;
    owner = task_get_by_pid(t->utest_capture_owner_pid);
    fenced = owner ? __atomic_load_n(&owner->utest_capture_fenced,
                                     __ATOMIC_ACQUIRE)
                   : (uint8_t)0;

    /* FIRST SNAPSHOT WINS, claimed by exchange rather than observed by a
     * check-then-store. Death paths are deliberately idempotent and can
     * overlap -- a racing self-exit and a remote kill both reach a transition
     * -- so two callers can read NONE and the LATER store would win, which is
     * the wrong one: the earliest reading is the true one, and a later one can
     * see a reap fence latched after this thread had already died. Since the
     * host EXEMPTS a fenced abandon, losing that race certifies genuinely lost
     * output as a deliberate teardown, which is precisely the masking this
     * evidence exists to remove. */
    expected = (uint8_t)UTEST_CAP_DEATH_NONE;
    if (!__atomic_compare_exchange_n(&thr->utest_cap_death, &expected,
                                     fenced ? (uint8_t)UTEST_CAP_DEATH_FENCED
                                            : (uint8_t)UTEST_CAP_DEATH_KILLED,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    /* The owner's stop epoch AS OF THIS DEATH. Recorded here and never
     * re-read at reap, because the reap barrier runs arbitrarily later: a peer
     * sharing this owner can exhaust the budget after this thread has already
     * died, and a reap comparing the epoch it finds THEN would report a killed
     * write as an intentional budget cut -- handing a lost payload the very
     * exemption the per-write narrowing was introduced to withdraw. Only the
     * exchange winner writes it, so the value belongs to the reading that won.
     */
    thr->utest_cap_death_epoch =
        owner ? __atomic_load_n(&owner->utest_capture_stop_epoch,
                                __ATOMIC_ACQUIRE)
              : 0u;
}

void task_utest_cap_note_task_death(struct task *t)
{
    uint32_t tid;

    if (!t)
        return;
    /* Every thread, not just thread 0: a task killed wholesale takes its
     * secondary threads down with it, and each of them may hold its own open
     * write on its own stack. */
    for (tid = 0; tid < t->num_threads && tid < THREAD_MAX; tid++)
        task_utest_cap_note_thread_death(t, &t->threads[tid]);
}
#endif

/* Centralized remote-death transition (see task.h). Idempotent: returns
 * immediately if the target is already dead, so concurrent kill paths and a
 * racing self-exit never double-teardown. Mirrors task_exit's TASK_DEAD-side
 * teardown for a process that will NEVER run its own task_exit. */
void task_wake_waiting_parent(uint32_t pid)
{
    uint32_t i;

    for (i = 0; i < num_tasks; i++) {
        if (tasks[i].state == TASK_WAITING &&
            tasks[i].wait_pid == (int32_t)pid) {
            tasks[i].state = TASK_READY;
            tasks[i].wait_pid = -1;
            sched_task_wake_ready(&tasks[i]);
            break;
        }
    }
}

static void task_reap_work_fn(void *arg)
{
    struct task *t = (struct task *)arg;
    if (!t || t->pid == 0 ||
        __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != TASK_DEAD)
        return;
    if (t == task_current()) {
        if (sys_wq)
            workqueue_enqueue_item(sys_wq, &t->reap_work, task_reap_work_fn, t);
        return;
    }
    task_cleanup(t->pid);
}

static void task_schedule_auto_reap(struct task *t)
{
    if (!t || !t->nt_auto_reap || t->pid == 0 || !sys_wq)
        return;
    if (__atomic_load_n(&t->cleaned_up, __ATOMIC_ACQUIRE) != 0u)
        return;
    workqueue_enqueue_item(sys_wq, &t->reap_work, task_reap_work_fn, t);
}

void task_terminate_remote(struct task *t, int32_t exit_code)
{
    uint64_t irq_flags;

    if (!t || t->state == TASK_DEAD)
        return;
#ifdef KERNEL_TESTS
    /* BEFORE the DEAD publish: the reap fence must be read while this
     * thread's death is still the current event. */
    task_utest_cap_note_task_death(t);
#endif
    /* Keep interrupts masked across retirement, status publication, teardown,
     * and parent wakeup so self-termination (e.g. via ob_job_terminate)
     * cannot be preempted mid-teardown after TASK_DEAD is visible. */
    irq_flags = local_irq_save();
    sched_task_retire_all(t);
    t->exit_status = exit_code;
    task_death_teardown(t);
    task_wake_waiting_parent(t->pid);
    local_irq_restore(irq_flags);

    /* Schedule off-CPU resource reaping for NT processes (nt_auto_reap == 1)
     * AFTER death publication and parent wakeup have completed. Runs in
     * sys_wq worker context so KILL_ON_JOB_CLOSE handles in the victim's table
     * cannot kill the caller and self-handles break their own ref cycle. */
    task_schedule_auto_reap(t);
}

static void task_exit_impl(int32_t status, int log_exit)
{
    uint32_t pid = current_task;

#ifdef KERNEL_TESTS
    /* Capture evidence first, while no death has been published yet: every
     * thread of this task is about to stop existing, and any of them may be
     * holding an open capture write on its own stack. */
    task_utest_cap_note_task_death(&tasks[pid]);
#endif
    /* Emit exit diagnostic BEFORE dead-state publication and CLI so a
     * synchronous disk-log flush (which can yield on AHCI I/O) never runs
     * after THREAD_DEAD/TASK_DEAD is visible and before parent wakeup. */
    if (log_exit) {
        klog(LOG_DEBUG, "sched", "Task %u (\"%s\") exited with status %d",
             (uint64_t)pid,
             tasks[pid].name ? tasks[pid].name : "?",
             (uint64_t)(uint32_t)status);
    }

    /* Keep interrupts disabled from the first dead-state publication through
     * teardown, parent wakeup, and the final scheduler handoff so a timer tick
     * cannot preempt a TASK_DEAD/THREAD_DEAD task before it wakes its parent
     * (find_next_task() excludes dead threads, which would strand waitpid). */
    __asm__ volatile("cli");

    /* Mark the process main thread DEAD under its APC lock FIRST -- before
     * TASK_DEAD is externally visible -- so a cross-thread KeInsertQueueApc
     * cannot enqueue onto a dead process's thread-0 in the window between the
     * two stores (KeInsertQueueApc rejects on the TARGET thread's state). */
    {
        uint64_t af;
        spin_lock_irqsave(&tasks[pid].threads[0].apc_lock, &af);
        tasks[pid].threads[0].state = THREAD_DEAD;
        spin_unlock_irqrestore(&tasks[pid].threads[0].apc_lock, af);
    }
    /* Run RundownRoutine for any APCs still queued on the dead main thread. */
    apc_rundown_thread(&tasks[pid].threads[0]);
    sched_task_retire_all(&tasks[pid]);
    tasks[pid].exit_status = status;
    /* Release every resource reclaimable at the DEAD transition (syscall-filter
     * count, OB process object, Job Object membership, leaked timer-resolution
     * request). Shared with the remote-kill, normal-return, and fatal-signal
     * death paths. Safe at this elevated IRQL: each sub-call takes only its own
     * irqsave lock and nests under no caller-held lock. The memory that needs
     * the reap barrier (stacks, CR3, PEB/TEB) frees later in task_cleanup. */
    task_death_teardown(&tasks[pid]);

    /* Send SIGCHLD to parent */
    if (pid != 0) {
        signal_send(tasks[pid].parent_pid, SIGCHLD);
    }

    /* Wake parent if it's waiting on us */
    task_wake_waiting_parent(pid);

    /* Schedule off-CPU resource reaping for NT-only children before yielding
     * away forever (IRQ-safe caller-owned work item; runs on sys_wq after this
     * task leaves the CPU). */
    task_schedule_auto_reap(&tasks[pid]);

    /* Force IRQL back to PASSIVE_LEVEL before abandoning context.
     *
     * Why: when sys_exit reaches us via INT 0x80, the IDT raises IRQL
     * to vector_to_irql(0x80) = 8 and lowers it back in its
     * irql_restore block. The forever-yield below means that handler
     * never returns, so this thread would go on yielding at a raised
     * level, which yield() reports. The next thread does not inherit
     * the level: it runs at the one saved in its own frame.
     *
     * Lowering here is safe because: (a) per-CPU current_irql is
     * the only state that needs cleanup; (b) task_exit() is an
     * invariant on "we own no spinlocks and no IRQL-elevated state
     * is load-bearing" -- a task exiting while holding a spinlock
     * is a different bug we'd want surfaced via the IRQL violation
     * NOT silenced; (c) KeLowerIrql clamps when old_irql > cur, so
     * if IRQL is already PASSIVE this is a no-op.
     *
     * Discovered 2026-04-20 via the user-mode test launcher: a
     * spawned test_*.exe binary calling sys_exit triggered
     * `IRQL violation in mutex_lock: CPU 0 at IRQL 8, max=1`
     * immediately after Task N exit, blocking the launcher's
     * subsequent klog calls and breaking the rest of boot.
     *
     * Forced (unbalanced) lower: the IDT restore is bypassed, so use
     * KeLowerIrqlForced to count + classify it as a forced lower rather
     * than tripping the monotonic-lower telemetry. */
    KeLowerIrqlForced(PASSIVE_LEVEL, "task_exit");

    /* Teardown and parent wakeup are complete; yield away forever. */
    for (;;) {
        yield();
        __asm__ volatile("sti; hlt; cli");
    }
}

void task_exit(int32_t status)
{
    task_exit_impl(status, 1);
}

void task_exit_from_fault(int32_t status)
{
    task_exit_impl(status, 0);
}

int32_t task_waitpid(uint32_t child_pid)
{
    struct task *child = task_get_by_pid(child_pid);

    /* Validate child PID through the published-slot gate so waitpid can never
     * block on an unpublished reserved slot when constructors finish out of order. */
    if (!child || child_pid == current_task) {
        klog(LOG_DEBUG, "sched", "Invalid child PID %u", (uint64_t)child_pid);
        return -1;
    }

    /* Verify this is actually our child */
    if (tasks[child_pid].parent_pid != current_task) {
        klog(LOG_DEBUG, "sched", "PID %u is not a child of PID %u",
               (uint64_t)child_pid, (uint64_t)current_task);
        return -1;
    }

    /* If child is already dead, return immediately */
    if (tasks[child_pid].state == TASK_DEAD) {
        int32_t status = tasks[child_pid].exit_status;
        task_cleanup(child_pid);
        return status;
    }

    /* Block ONLY the calling thread on the child's manual-reset exit_event so
     * runnable sibling threads in the parent process keep making progress. */
    while (tasks[child_pid].state != TASK_DEAD)
        event_wait(&tasks[child_pid].exit_event);
    tasks[current_task].wait_pid = -1;

    /* When we wake up, child has exited */
    {
        int32_t status = tasks[child_pid].exit_status;
        task_cleanup(child_pid);
        return status;
    }
}

static void thread_free_stacks(struct thread *thr);  /* defined below thread_join */

void task_reclaim_unpublished_slot(uint32_t pid)
{
    uint64_t rflags;

    if (pid == 0u || pid >= TASK_MAX)
        return;

    rflags = local_irq_save();
    if (pid + 1u == num_tasks && tasks[pid].state == TASK_DEAD) {
        num_tasks = pid;
        tasks[pid].pid = 0;
        tasks[pid].num_threads = 0;
    }
    local_irq_restore(rflags);
}

void task_cleanup(uint32_t pid)
{
    if (pid >= num_tasks || pid == 0)
        return;

    if (tasks[pid].state != TASK_DEAD)
        return;

    /* Exactly-once guard: concurrent or repeated callers (waitpid + kworker
     * reaper) never double-free stacks, handle tables, or address spaces. */
    if (__atomic_exchange_n(&tasks[pid].cleaned_up, 1u, __ATOMIC_ACQ_REL) != 0u)
        return;

    /* Free the syscall filter + its whole retire chain. Safe here: the task is
     * DEAD, so no thread of it can be mid-dispatch reading a retired snapshot. */
    syscall_filter_task_teardown(&tasks[pid]);

    /* Free the unveil list at the same reap barrier (no thread mid file-open). */
    pledge_unveil_teardown(&tasks[pid]);

    /* Free the per-process environment + argv arrays at the same barrier (task
     * is DEAD, no thread of it reads environ; env_free takes no lock). */
    env_free(&tasks[pid]);

    /* Close all handles and free handle table. Snapshot the occupied-slot count
     * first for the reap-cleanup log. Closing a file handle drives
     * ObpFreeHandle -> file_on_close -> vfs_close, which also releases that
     * file's share-mode entry and triggers delete-on-close, so those per-file
     * resources are reclaimed here as a side effect of the handle sweep.
     * (Byte-range locks and oplocks are NOT released by vfs_close and are
     * tracked as concrete follow-ups -- see the process exit cleanup notes.) */
    {
        uint32_t handles_closed = tasks[pid].handle_table.count;
        ob_handle_table_destroy(&tasks[pid].handle_table);
        klog(LOG_DEBUG, "task", "PID %u reap cleanup: %u handles closed",
             (uint64_t)pid, (uint64_t)handles_closed);
    }

    /* Free kernel stack (task-level, thread 0), plus any stack a task_exec
     * superseded and parked. Both go through task_free_kernel_stack(), which
     * carries the allocator discrimination and the uninstall-guard-before-PMM
     * -free rule (see its comment for the two 2026-04-20 incidents).
     *
     * The parked stack is safe to free here because the task is OFF-CPU, and
     * that property now rests on the dispatcher rather than on the caller:
     * dispatch uses the single global current_task (APs never run scheduled
     * tasks), so a TASK_DEAD task cannot be executing anywhere while this
     * runs. It used to be stated as "task_cleanup runs only after the parent
     * observed TASK_DEAD in task_waitpid", which stopped being true of every
     * caller when the usermode launcher's run-boundary reap began cleaning
     * capture-owning descendants it had terminated itself
     * (u_capture_reap_tree, src/kernel/test/test_usermode.c) with no waitpid
     * anywhere in that chain. If the task exited before reaching another
     * exec, this is where its last stale stack goes back. */
    if (tasks[pid].stack_base) {
        task_free_kernel_stack(tasks[pid].stack_base);
        tasks[pid].stack_base = (uint8_t *)0;
    }
    if (tasks[pid].stack_pending_free) {
        task_free_kernel_stack(tasks[pid].stack_pending_free);
        tasks[pid].stack_pending_free = (uint8_t *)0;
    }
    tasks[pid].threads[0].kernel_rsp = 0;
    /* Thread 0's task-owned stack is freed here (NOT via thread_free_stacks,
     * which only runs for secondary threads below), so clear its SEH chain head
     * on this path too -- upholds "no KI_TRY chain head outlives its stack" for
     * thread 0. */
    tasks[pid].threads[0].kernel_exception_list = (struct ki_exception_registration *)0;
    tasks[pid].threads[0].root_override = 0;
    thread_free_xsave(&tasks[pid].threads[0]);

#ifdef KERNEL_TESTS
    /* Emit any open-write capture evidence for EVERY thread of this task, and
     * thread 0 above all: a task killed wholesale never runs any of its
     * threads again, so none of them reach thread_reap_kernel_slot, and the
     * MAIN thread is where an ordinary test binary does its writing. Scoping
     * this to the secondary-thread loop below would have left the common case
     * -- a binary killed by timeout or by the descendant reap while inside
     * write() -- producing no record at all, which is the exact silence this
     * evidence exists to break.
     *
     * Ordered before TASK_UTEST_CAPTURE_UNLINK clears owner_pid further down,
     * which is what the settlement resolves the owner slot through. It is NOT
     * before every stack free -- thread 0's task-owned stack is released
     * above -- and settlement must therefore never read stack-resident state:
     * the evidence lives in the TCB precisely so it outlives the stack. The death outcome each
     * thread carries was snapshotted at its real death transition, so nothing
     * here re-reads the reap fence. */
    {
        uint32_t ti;
        for (ti = 0; ti < tasks[pid].num_threads && ti < THREAD_MAX; ti++) {
            test_usermode_cap_settle_dead_thread(&tasks[pid],
                                                 &tasks[pid].threads[ti]);
            thread_utest_cap_reset(&tasks[pid].threads[ti]);
        }
    }
#endif

    /* Ensure every thread of this dead task is off all run queues and its Ob
     * thread object is retired before any stack or TCB storage is freed. */
    sched_task_retire_all(&tasks[pid]);
    {
        uint32_t ti;
        for (ti = 0; ti < tasks[pid].num_threads && ti < THREAD_MAX; ti++)
            ob_thread_mark_dead(pid, ti);
    }

    /* Free per-thread kernel + user stacks + TEBs for secondary threads */
    {
        uint32_t ti;
        for (ti = 1; ti < tasks[pid].num_threads; ti++) {
            /* Publish THREAD_DEAD under apc_lock and run RundownRoutine for any
             * still-queued APCs BEFORE freeing the stack: task_exit only marked
             * thread 0, so a secondary thread can reach here THREAD_READY with
             * queued APCs. The DEAD publish also makes a late cross-task
             * KeInsertQueueApc reject this slot instead of enqueuing onto a
             * thread whose stack is being freed. (Task is TASK_DEAD -- no other
             * CPU runs it -- so this is race-free.) */
            {
                uint64_t af;
                spin_lock_irqsave(&tasks[pid].threads[ti].apc_lock, &af);
                tasks[pid].threads[ti].state = THREAD_DEAD;
                spin_unlock_irqrestore(&tasks[pid].threads[ti].apc_lock, af);
            }
            apc_rundown_thread(&tasks[pid].threads[ti]);
            thread_free_stacks(&tasks[pid].threads[ti]);
            thread_free_xsave(&tasks[pid].threads[ti]);
            /* Its user stack and TEB are pages of the process's root, freed
             * with it below. */
            tasks[pid].threads[ti].user_stack_va = 0;
            tasks[pid].threads[ti].user_stack_pages = 0;
            tasks[pid].threads[ti].teb = (void *)0;
            tasks[pid].threads[ti].kernel_gs_base = 0;
        }
    }

    /* Release this process's security tokens before the slot is reclaimable.
     * The primary token is an Ob-owned dup assigned at fork/create; every thread
     * slot may hold an Ob-owned impersonation token if it exited without calling
     * RevertToSelf. Without this teardown a process that forked or impersonated
     * leaks token objects, and a reused slot would carry a stale primary-token
     * pointer (stale security state). Loop ALL threads (thread 0 included; the
     * secondary loop above starts at 1); the exchange-to-NULL is idempotent so a
     * slot already cleared by thread_reap_kernel_slot derefs nothing twice. */
    {
        uint32_t ti;
        for (ti = 0; ti < tasks[pid].num_threads; ti++) {
            ACCESS_TOKEN *imp = (ACCESS_TOKEN *)__atomic_exchange_n(
                &tasks[pid].threads[ti].impersonation_token, (void *)0,
                __ATOMIC_ACQ_REL);
            if (imp)
                PsDereferencePrimaryToken(imp);
        }
        {
            /* Out of the slot before the reference is dropped, under the lock
             * PsReferencePrimaryToken takes: a reader gets a token it holds or
             * none. */
            PsDereferencePrimaryToken(PsDetachPrimaryToken(&tasks[pid]));
        }
    }

    /* Release the task's claim on its charge ledger, AFTER every teardown step
     * that can destroy an object body -- and the invariant is exactly that, not a
     * line number. The release decides which outstanding obligations are orphans
     * with no holder left to return them, and reclaims those as leaks. So it must
     * follow EVERY path that still owes a return:
     *
     *   - ob_handle_table_destroy above, which returns the charges the task's own
     *     handles held. Deciding before it would report every open handle a leak.
     *   - apc_rundown_thread in the per-thread loop above. No production code
     *     registers a rundown routine today, but the mechanism runs an arbitrary
     *     caller-supplied function outside apc_lock precisely so one MAY free an
     *     object body, and this ordering is what keeps that future routine from
     *     turning into a false leak.
     *   - the ACCESS_TOKEN derefs immediately above. Token bodies are
     *     ob_alloc_object allocations, so a body obligation released before them
     *     would be reclaimed-as-orphan and counted a leak on EVERY process exit
     *     that had a primary token -- which is every one of them.
     *
     * Anything still outstanding after all of that is genuinely either held by a
     * resource that legitimately outlives the task (left alone) or orphaned. */
    quota_ledger_task_release(&tasks[pid]);

    /* Its pages go with the root below. */
    tasks[pid].user_stack_base = (uint8_t *)0;

    /* Reset the TLS state; its pages go with the root below. */
    {
        uint64_t flags;
        spin_lock_irqsave(&tls_lock, &flags);
        tasks[pid].tls_expansion_allocated = 0;
        tasks[pid].tls_bitmap = 0;
        {
            uint32_t w;
            for (w = 0; w < TLS_EXPANSION_BITMAP_WORDS; w++)
                tasks[pid].tls_expansion_bitmap[w] = 0;
        }
        spin_unlock_irqrestore(&tls_lock, flags);
    }

    POST16(POST16_TLS_EXPAND_CLEAN);

    /* Tear down the address space last: its tables and every page the process
     * owns. A section's pages are not its own; its views go after.
     *
     * cr3 == 0 means a kernel task, or one that has not started its program
     * -- nothing per-process to free.
     *
     * Safety: never free the PML4 that is the CR3 currently loaded on
     * THIS CPU -- the page walker would then traverse freed (and soon
     * reused) frames. All current callers (task_waitpid, the user-mode
     * launcher) run from a DIFFERENT task whose CR3 differs; switching to
     * the kernel CR3 first is defense in depth for any future
     * self-reaping path.
     *
     * SMP precondition (shared with the per-thread reap loop above):
     * this only frees the dead task's frames because TASK_DEAD implies
     * the task is off-CPU on EVERY CPU. The local-CR3 guard does NOT
     * prove that on its own -- a proven-off-CPU-on-all-CPUs reap barrier
     * lands with the per-CPU run queues work (SMP phase 2). Today's flat
     * single-CPU scheduler (one global current_task cursor) makes the
     * dead task off-CPU before any reaper runs, so the assumption holds. */
    if (tasks[pid].cr3) {
        uintptr_t cur_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cur_cr3));
        if (cur_cr3 == tasks[pid].cr3)
            __asm__ volatile("mov %0, %%cr3"
                             : : "r"(vmm_get_kernel_cr3()) : "memory");
        vmm_destroy_user_pml4(tasks[pid].cr3);
        tasks[pid].cr3 = 0;
    }
    ObRundownSectionViews(pid);

    /* A reaped slot is no longer a member of anybody's output-capture tree.
     *
     * Unlinked HERE, at the reap barrier, because these are the fields every
     * capture tree walk selects on and nothing else clears them on the death
     * path -- neither task_exit nor task_terminate_remote touches them, so a
     * cleaned-up child kept advertising itself as live and the usermode
     * launcher's run-boundary reap selected it and called task_cleanup on a
     * slot the ring-3 parent's own waitpid had already cleaned. That is
     * survivable only while every sub-teardown above happens to be
     * idempotent, which none of them declares.
     *
     * UNLINK, not reset: the full reset would also clear the stop latch and
     * the sequence counter, and this runs on the OWNER too. See
     * task_utest_capture_unlink for why that would un-fence a descendant
     * that outlived the reap and restart its record numbering.
     *
     * Safe at this point: every reader of these fields runs while the task is
     * alive (the write path) or before cleanup (the launcher's report and
     * leak snapshots, which are taken from the live TCB). */
    TASK_UTEST_CAPTURE_UNLINK(&tasks[pid]);

    tasks[pid].kernel_rsp = 0;
    tasks[pid].rsp = 0;
}

/* ============================================================================
 * Thread functions -- per-task kernel threads
 *
 * Threads share the same PID and address space as the parent task.
 * Each thread has its own stack. The scheduler treats threads as
 * additional runnable entities within a task.
 *
 * kthread_create() adds a new kernel-mode schedulable thread to the current task.
 * The scheduler gives time slices to ALL threads across ALL tasks.
 * ============================================================================ */

/* Thread entry wrapper -- sets up the thread function call and handles exit.
 * Thread entry pointer is in r12, argument pointer is in r13 (set by thread_create). */
static void thread_wrapper(void)
{
    thread_entry_t entry;
    void *arg;

    __asm__ volatile("mov %%r12, %0" : "=r"(entry));
    __asm__ volatile("mov %%r13, %0" : "=r"(arg));

    entry(arg);

    /* Thread returned -- exit cleanly */
    thread_exit(0);
}

/* ---- TLS slot allocation (64 static + 1024 expansion) ------------------- */

/*
 * TLS expansion array VA: 2 pages (8 KiB = 1024 x 8 bytes) per task.
 * Placed below the TEB region: 0x7FFD0000 (below the first thread's TEB at 0x7FFDA000).
 */

/* tls_lock defined at top of file with other static state */

/* Free a contiguous PMM allocation (N pages starting at phys) */
static void pmm_free_pages(uintptr_t phys, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count; i++)
        pmm_free_frame(phys + (uintptr_t)i * 4096);
}

/* Demand-allocate the expansion array for a task's TEB.
 *
 * Two-phase: slow PMM frame allocation OUTSIDE the spinlock, then under the
 * spinlock either commit (we won the race) or free our frames and return
 * success (someone else won; their array is usable). The mapping
 * runs UNDER the lock so a race-loser can never touch the winner's PTEs.
 *
 * Returns 0 on success, -1 on failure. */
static int tls_expansion_demand_alloc(uint32_t pid)
{
    uintptr_t exp_virt = TLS_EXPANSION_VA_BASE;
    uintptr_t exp_phys;
    uint64_t flags;
    TEB *teb;
    int mapped;

    if (!tasks[pid].teb || !tasks[pid].cr3) return -1;

    /* Slow PMM allocation outside the spinlock. */
    exp_phys = pmm_alloc_contiguous(TLS_EXPANSION_PAGES);
    if (!exp_phys) return -1;
    memset(mm_phys_to_hhdm(exp_phys), 0, TLS_EXPANSION_PAGES * 4096u);

    /* Lock-held commit: if we lost the race, free our frames and return.
     * Otherwise install the PTEs and commit. */
    spin_lock_irqsave(&tls_lock, &flags);
    if (tasks[pid].tls_expansion_allocated) {
        spin_unlock_irqrestore(&tls_lock, flags);
        pmm_free_frame(exp_phys);
        pmm_free_frame(exp_phys + 4096);
        return 0;
    }

    /* We won. Map the pages as the process's own. */
    mapped = vmm_map_user_range(tasks[pid].cr3, exp_virt, exp_phys, TLS_EXPANSION_PAGES,
                                VMM_USER_RW | VMM_FLAG_NX | VMM_FLAG_PAGE_OWNED) == 0;
    teb = (TEB *)tasks[pid].teb;
    if (!mapped || !teb) {
        if (mapped)
            vmm_unmap_user_range(tasks[pid].cr3, exp_virt, TLS_EXPANSION_PAGES);
        else
            pmm_free_pages(exp_phys, TLS_EXPANSION_PAGES);
        spin_unlock_irqrestore(&tls_lock, flags);
        return -1;
    }
    teb->TlsExpansionSlots = (void *)exp_virt;
    tasks[pid].tls_expansion_allocated = 1;
    spin_unlock_irqrestore(&tls_lock, flags);

    POST16(POST16_TLS_EXPAND_ALLOC);
    return 0;
}

int tls_alloc(uint32_t pid)
{
    uint64_t bm, flags;
    uint32_t i, w;
    int result = -1;
    int need_expansion_alloc = 0;

    if (pid >= num_tasks) return -1;

    POST16(POST16_TLS_EXPAND);

retry:
    spin_lock_irqsave(&tls_lock, &flags);

    /* Try static slots first (0-63) */
    bm = tasks[pid].tls_bitmap;
    for (i = 0; i < TLS_MINIMUM_AVAILABLE; i++) {
        if (!(bm & (1ULL << i))) {
            tasks[pid].tls_bitmap |= (1ULL << i);
            result = (int)i;
            goto out;
        }
    }

    /* Static exhausted -- try expansion slots (64-1087) */
    for (w = 0; w < TLS_EXPANSION_BITMAP_WORDS; w++) {
        bm = tasks[pid].tls_expansion_bitmap[w];
        for (i = 0; i < 64; i++) {
            if (!(bm & (1ULL << i))) {
                if (!tasks[pid].tls_expansion_allocated) {
                    /* Must do slow allocation outside the lock. Drop lock,
                     * allocate, then retry the whole scan (state may have
                     * changed while we were unlocked). */
                    need_expansion_alloc = 1;
                    goto out;
                }
                tasks[pid].tls_expansion_bitmap[w] |= (1ULL << i);
                result = (int)(TLS_MINIMUM_AVAILABLE + w * 64 + i);
                goto out;
            }
        }
    }

out:
    spin_unlock_irqrestore(&tls_lock, flags);

    if (need_expansion_alloc) {
        need_expansion_alloc = 0;
        if (tls_expansion_demand_alloc(pid) < 0)
            return -1;
        goto retry;
    }
    return result;
}

int tls_free(uint32_t pid, uint32_t index)
{
    uint64_t flags;
    int result = -1;

    if (pid >= num_tasks || index >= TLS_MAXIMUM_AVAILABLE) return -1;

    spin_lock_irqsave(&tls_lock, &flags);

    if (index < TLS_MINIMUM_AVAILABLE) {
        /* Static slot */
        if (!(tasks[pid].tls_bitmap & (1ULL << index)))
            goto out;
        tasks[pid].tls_bitmap &= ~(1ULL << index);
        if (tasks[pid].teb) {
            TEB *teb = (TEB *)tasks[pid].teb;
            teb->TlsSlots[index] = 0;
        }
    } else {
        /* Expansion slot */
        uint32_t exp_index = index - TLS_MINIMUM_AVAILABLE;
        uint32_t word = exp_index / 64;
        uint32_t bit = exp_index % 64;
        if (!(tasks[pid].tls_expansion_bitmap[word] & (1ULL << bit)))
            goto out;
        tasks[pid].tls_expansion_bitmap[word] &= ~(1ULL << bit);
        if (tasks[pid].teb) {
            TEB *teb = (TEB *)tasks[pid].teb;
            if (teb->TlsExpansionSlots) {
                uint64_t *slots = (uint64_t *)teb->TlsExpansionSlots;
                slots[exp_index] = 0;
            }
        }
    }
    result = 0;

out:
    spin_unlock_irqrestore(&tls_lock, flags);
    return result;
}

uint64_t tls_get_value(uint32_t pid, uint32_t index)
{
    uint64_t flags, result = 0;

    if (pid >= num_tasks || index >= TLS_MAXIMUM_AVAILABLE || !tasks[pid].teb)
        return 0;

    spin_lock_irqsave(&tls_lock, &flags);

    if (index < TLS_MINIMUM_AVAILABLE) {
        result = ((TEB *)tasks[pid].teb)->TlsSlots[index];
    } else {
        TEB *teb = (TEB *)tasks[pid].teb;
        if (teb->TlsExpansionSlots)
            result = ((uint64_t *)teb->TlsExpansionSlots)[index - TLS_MINIMUM_AVAILABLE];
    }

    spin_unlock_irqrestore(&tls_lock, flags);
    return result;
}

void tls_set_value(uint32_t pid, uint32_t index, uint64_t value)
{
    uint64_t flags;
    TEB *teb;

    if (pid >= num_tasks || index >= TLS_MAXIMUM_AVAILABLE || !tasks[pid].teb)
        return;

    /* Demand-allocate outside the lock for expansion writes. */
    if (index >= TLS_MINIMUM_AVAILABLE && !tasks[pid].tls_expansion_allocated) {
        if (tls_expansion_demand_alloc(pid) < 0)
            return;
    }

    spin_lock_irqsave(&tls_lock, &flags);

    if (index < TLS_MINIMUM_AVAILABLE) {
        ((TEB *)tasks[pid].teb)->TlsSlots[index] = value;
    } else {
        teb = (TEB *)tasks[pid].teb;
        if (teb->TlsExpansionSlots)
            ((uint64_t *)teb->TlsExpansionSlots)[index - TLS_MINIMUM_AVAILABLE] = value;
    }

    spin_unlock_irqrestore(&tls_lock, flags);
}

/* Make a built thread schedulable, or leave it suspended: it has not run until
 * NtResumeThread. A reused slot must not inherit a stale suspend count. */
static void thread_publish(struct thread *thr, int suspended)
{
    thr->suspend_count = suspended ? 1u : 0u;
    thr->suspended_while_blocked = 0;
    thr->state = suspended ? THREAD_BLOCKED : THREAD_READY;
}

void thread_change_begin(void)
{
    mutex_lock(&tasks[current_task].thread_lock);
}

void thread_change_end(void)
{
    mutex_unlock(&tasks[current_task].thread_lock);
}

static int kthread_build(thread_entry_t entry, void *arg, uint32_t stack_size, int suspended)
{
    uint32_t task_idx = current_task;
    struct task *t = &tasks[task_idx];
    uint32_t tid;
    uint8_t *stack;
    uint64_t *sp;

    for (tid = 1; tid < t->num_threads; tid++) {
        if (t->threads[tid].state == THREAD_FREE)
            break;
    }

    if (tid == t->num_threads && t->num_threads >= THREAD_MAX) {
        klog(LOG_ERROR, "sched", "thread_create: max threads reached (PID %u)",
               (uint64_t)t->pid);
        return -1;
    }

    /* Use at least THREAD_STACK_SIZE */
    if (stack_size < THREAD_STACK_SIZE)
        stack_size = THREAD_STACK_SIZE;

    /* Guarded thread stack at its direct-map address (kstack.h), whole pages:
     * the size is rounded up and recorded so thread_free_stacks frees exactly
     * what was allocated. */
    stack_size = (stack_size + 4095u) & ~(uint32_t)4095u;
    stack = (uint8_t *)kstack_alloc(stack_size / 4096u, "GUARD: kernel thread stack overflow");
    if (!stack) {
        klog(LOG_ERROR, "sched", "thread_create: cannot allocate a guarded stack");
        return -1;
    }

    /* Build initial interrupt frame on thread stack.
     * Same layout as task_create: 22 qwords for ISR stub restore + iretq. */
    sp = (uint64_t *)(stack + stack_size);
    sp = (uint64_t *)((uint64_t)sp & ~0xFULL);

    {
        uint64_t new_rsp = (uint64_t)sp;

        sp -= 22;
        sp[0]  = 0;                           /* r15 */
        sp[1]  = 0;                           /* r14 */
        sp[2]  = (uint64_t)arg;               /* r13 = argument */
        sp[3]  = (uint64_t)entry;             /* r12 = entry function */
        sp[4]  = 0;                           /* r11 */
        sp[5]  = 0;                           /* r10 */
        sp[6]  = 0;                           /* r9 */
        sp[7]  = 0;                           /* r8 */
        sp[8]  = 0;                           /* rbp */
        sp[9]  = 0;                           /* rdi */
        sp[10] = 0;                           /* rsi */
        sp[11] = 0;                           /* rdx */
        sp[12] = 0;                           /* rcx */
        sp[13] = 0;                           /* rbx */
        sp[14] = 0;                           /* rax */
        sp[15] = 0;                           /* int_no */
        sp[16] = 0;                           /* err_code */
        sp[17] = (uint64_t)thread_wrapper;    /* rip */
        sp[18] = GDT_KERNEL_CODE;             /* cs = 0x08 */
        sp[19] = 0x202;                       /* rflags: IF set */
        sp[20] = new_rsp;                     /* rsp after iretq */
        sp[21] = GDT_KERNEL_DATA;             /* ss = 0x10 */
    }

    /* Initialize thread control block */
    t->threads[tid].id = tid;
    /* Stay NON-insertable (FREE) until the APC state is reset below, so a stale
     * cross-thread KeInsertQueueApc cannot enqueue into a half-reset queue
     * during slot reuse. Promoted to THREAD_READY after the APC reset. */
    t->threads[tid].state = THREAD_FREE;
    t->threads[tid].rsp = (uint64_t)sp;
    t->threads[tid].stack_base = stack;
    t->threads[tid].stack_size = stack_size;
    t->threads[tid].parent_task = task_idx;
    t->threads[tid].exit_status = 0;
    t->threads[tid].join_tid = -1;
    t->threads[tid].event_blocked_on = (struct event *)0;
    t->threads[tid].priority        = sched_prio_to_nt((uint8_t)SCHED_PRIO_KERNEL);
    t->threads[tid].base_priority   = t->threads[tid].priority;
    t->threads[tid].sched_prio      = (uint8_t)SCHED_PRIO_KERNEL;
    t->threads[tid].sched_base_prio = (uint8_t)SCHED_PRIO_KERNEL;
    memset(t->threads[tid].sched_pi_counts, 0,
           sizeof(t->threads[tid].sched_pi_counts));
    t->threads[tid].suspended_while_blocked = 0;
    t->threads[tid].rq_queued = 0;
    t->threads[tid].rq_prio   = 0;
    t->threads[tid].rq_cpu    = 0;
    t->threads[tid].rq_owner  = (run_queue_t *)0;
    t->threads[tid].rq_next   = (struct thread *)0;
    t->threads[tid].rq_prev   = (struct thread *)0;
    t->threads[tid].previous_mode = 0;  /* KernelMode: reused slot must not inherit a stale NT probe-gating flag */
    t->threads[tid].in_system_service = 0;  /* reused slot must not inherit a stale system-service flag */
#ifdef KERNEL_TESTS
    thread_utest_cap_reset(&t->threads[tid]);  /* nor a stale open capture write */
#endif
    t->threads[tid].impersonation_token = (void *)0;  /* no stale impersonation on slot reuse */
    fault_site_reset_thread(&t->threads[tid]);  /* no stale site marker on slot reuse */
    t->threads[tid].kernel_exception_list = (struct ki_exception_registration *)0;  /* no stale KI_TRY chain */
    thread_free_xsave(&t->threads[tid]);  /* no stale FPU/PKRU state on slot reuse */
    t->threads[tid].root_override = 0;
    t->threads[tid].pledge_pending = 0;
    t->threads[tid].kernel_rsp = 0;  /* kernel thread -- no rsp0 switching */
    t->threads[tid].kernel_stack_base = (uint8_t *)0;
    t->threads[tid].kernel_stack_pages = 0;
    t->threads[tid].user_stack_va = 0;
    t->threads[tid].user_stack_pages = 0;
    t->threads[tid].teb = (void *)0;          /* kernel thread -- no TEB */
    t->threads[tid].kernel_gs_base = 0;
    /* APC state: reset the per-thread queues + region counters under the APC
     * lock. On a reused slot this clears any stale binding before the thread
     * becomes insertable; the lock is persistent (BSS-zero on first use). */
    {
        uint64_t af;
        spin_lock_irqsave(&t->threads[tid].apc_lock, &af);
        apc_thread_init(&t->threads[tid].apc_state, t);
        t->threads[tid].kernel_apc_disable  = 0;
        t->threads[tid].special_apc_disable = 0;
        spin_unlock_irqrestore(&t->threads[tid].apc_lock, af);
    }
    /* APC state is now valid -- make the thread schedulable + insertable. */
    thread_publish(&t->threads[tid], suspended);
    /* Register thread with Object Manager */
    ob_thread_create(&t->threads[tid], t->pid);
    /* Counted last: until then nothing runs it or finds it. */
    if (tid == t->num_threads)
        __atomic_store_n(&t->num_threads, tid + 1, __ATOMIC_RELEASE);
    if (!suspended)
        sched_enqueue_thread(&t->threads[tid]);

    klog(LOG_DEBUG, "sched", "Thread %u created in task %u (\"%s\")",
           (uint64_t)tid, (uint64_t)t->pid,
           t->name ? t->name : "?");

    return (int)tid;
}

static int kthread_create_state(thread_entry_t entry, void *arg, uint32_t stack_size, int suspended)
{
    int tid;

    thread_change_begin();
    tid = kthread_build(entry, arg, stack_size, suspended);
    thread_change_end();
    return tid;
}

int kthread_create(thread_entry_t entry, void *arg, uint32_t stack_size)
{
    return kthread_create_state(entry, arg, stack_size, 0);
}

/* ============================================================================
 * uthread_create() -- create a user-mode thread in the current task.
 *
 * Builds a ring-3 iret frame with its own kernel stack (PMM, 8 KiB + guard)
 * and user stack (PMM + vmm_map_user_range, 16 KiB per thread).
 * Requires the parent task to have a PEB (rejects kernel tasks).
 * ============================================================================ */

/* Free a per-thread kernel stack run whose FIRST page is the guard.
 *
 * The uthread run is [guard][stack pages...] with kernel_stack_base pointing at
 * the GUARD, unlike a task-level stack (task_free_kernel_stack) whose base is
 * the first usable page. Both obey the same rule: the guard's identity PTE must
 * be restored before any frame in the run goes back to the PMM, or the next
 * allocator that writes through that address faults in kernel mode. Every
 * uthread_create rollback and thread_free_stacks route through here so the rule
 * exists once -- five open-coded copies of the free loop is how the 2026-04-20
 * defect survived on this path after the task-level one was fixed. */
static void uthread_free_kernel_stack(uintptr_t kstack_lo, uint32_t kstack_pages)
{
    if (!kstack_lo || !kstack_pages)
        return;
    /* kstack_free restores the guard before any frame goes back, and retries a
     * run whose guard it cannot restore yet. */
    (void)kstack_free(kstack_lo, kstack_pages);
}

static int uthread_build(thread_entry_t entry, void *arg, uint32_t user_stack_size, int suspended)
{
    uint32_t task_idx = current_task;
    struct task *t = &tasks[task_idx];
    uint32_t tid;
    uint64_t *sp;
    uint32_t kstack_pages = 2;  /* 8 KiB usable; kstack_alloc adds the guard */
    uint32_t ustack_pages;
    uintptr_t kstack_lo, ustack_phys;
    uint8_t *kstack;
    uintptr_t ustack_va;

    /* Reject kernel tasks (no PEB) */
    if (!t->peb) {
        klog(LOG_ERROR, "sched",
             "uthread_create: PID %u has no PEB (kernel task)",
             (uint64_t)t->pid);
        return -1;
    }

    if (t->num_threads >= THREAD_MAX) {
        klog(LOG_ERROR, "sched",
             "uthread_create: max threads reached (PID %u)",
             (uint64_t)t->pid);
        return -1;
    }

    if (user_stack_size < USER_STACK_SIZE)
        user_stack_size = USER_STACK_SIZE;
    if (user_stack_size > USER_THREAD_STACK_BASE - USER_VM_LIMIT)
        return -1;
    /* Round up to page multiple */
    user_stack_size = (user_stack_size + 4095) & ~(uint32_t)4095;
    ustack_pages = user_stack_size / 4096;

    /* Per-thread KERNEL stack: 8 KiB at its direct-map address, guard below
     * (kstack.h). Refuse the thread rather than run ring-3 code on an
     * unguarded kernel stack. */
    kstack_lo = kstack_alloc(kstack_pages, "GUARD: user thread kernel stack overflow");
    if (!kstack_lo) {
        klog(LOG_ERROR, "sched", "uthread_create: cannot allocate a guarded kernel stack");
        return -1;
    }
    kstack = (uint8_t *)kstack_lo;

    /* Allocate per-thread USER stack (PMM: 16 KiB) */
    ustack_phys = pmm_alloc_contiguous(ustack_pages);
    if (!ustack_phys) {
        klog(LOG_ERROR, "sched",
             "uthread_create: cannot allocate user stack");
        uthread_free_kernel_stack(kstack_lo, kstack_pages);
        return -1;
    }

    tid = t->num_threads;

    if (!t->cr3) {
        klog(LOG_ERROR, "sched",
             "uthread_create: PID %u has no per-process PML4",
             (uint64_t)t->pid);
        uthread_free_kernel_stack(kstack_lo, kstack_pages);
        pmm_free_pages(ustack_phys, ustack_pages);
        return -1;
    }
    /* The highest free range below USER_THREAD_STACK_BASE, including one
     * PROT_NONE guard page below the usable stack: a forked child keeps the
     * stack of the thread it was forked from, so a thread id does not name a
     * free address. */
    uintptr_t guard_va = vmm_user_free_below(t->cr3, USER_VM_LIMIT, USER_THREAD_STACK_BASE,
                                             user_stack_size + VMM_PAGE_SIZE);
    if (!guard_va) {
        klog(LOG_ERROR, "sched", "uthread_create: no room for a user stack");
        uthread_free_kernel_stack(kstack_lo, kstack_pages);
        pmm_free_pages(ustack_phys, ustack_pages);
        return -1;
    }
    ustack_va = guard_va + VMM_PAGE_SIZE;

    /* Install the 1-page PROT_NONE guard page (Present=0, PAGE_OWNED) below
     * the usable stack so vmm_user_free_below() keeps it reserved, fork clones
     * it, teardown reclaims it, and stack overflow faults into
     * EXCEPTION_STACK_OVERFLOW. */
    if (vmm_fill_user_pages(t->cr3, guard_va, ustack_va, 0ULL, NULL, NULL) != 0) {
        klog(LOG_ERROR, "sched", "uthread_create: cannot install stack guard at 0x%lx", (uint64_t)guard_va);
        uthread_free_kernel_stack(kstack_lo, kstack_pages);
        pmm_free_pages(ustack_phys, ustack_pages);
        return -1;
    }

    /* Map user stack pages into the process's root */
    memset(mm_phys_to_hhdm(ustack_phys), 0, user_stack_size);
    if (vmm_map_user_range(t->cr3, ustack_va, ustack_phys, ustack_pages,
                           VMM_USER_RW | VMM_FLAG_NX | VMM_FLAG_PAGE_OWNED) != 0) {
        klog(LOG_ERROR, "sched", "uthread_create: cannot map a user stack at 0x%lx", (uint64_t)ustack_va);
        vmm_unmap_user_range(t->cr3, guard_va, 1u);
        uthread_free_kernel_stack(kstack_lo, kstack_pages);
        pmm_free_pages(ustack_phys, ustack_pages);
        return -1;
    }

    /* Allocate per-thread TEB at a distinct user VA */
    {
        TEB *thread_teb = teb_alloc_for_task(task_idx, tid,
                                              ustack_va, user_stack_size,
                                              t->peb);
        if (!thread_teb) {
            klog(LOG_ERROR, "sched",
                 "uthread_create: TEB alloc failed for PID %u TID %u",
                 (uint64_t)t->pid, (uint64_t)tid);
            vmm_unmap_user_range(t->cr3, guard_va, ustack_pages + 1u);
            uthread_free_kernel_stack(kstack_lo, kstack_pages);
            return -1;
        }
        t->threads[tid].teb = (void *)thread_teb;
        t->threads[tid].kernel_gs_base =
            (uint64_t)(uintptr_t)thread_teb;
    }

    /* Build ring-3 iret frame on the KERNEL stack.
     * Same 22-qword layout as task_exec().
     * CS = GDT_USER_CODE | 3, SS = GDT_USER_DATA | 3, RFLAGS = 0x202. */
    {
        /* Usable kernel stack: skip guard page (page 0), use pages 1-2 */
        uint8_t *kstack_top = kstack + kstack_pages * 4096;
        sp = (uint64_t *)kstack_top;
        sp = (uint64_t *)((uint64_t)sp & ~0xFULL);
    }

    {
        uint64_t user_rsp = (ustack_va + user_stack_size) & ~0xFULL;

        sp -= 22;
        sp[0]  = 0;                                /* r15 */
        sp[1]  = 0;                                /* r14 */
        sp[2]  = (uint64_t)arg;                    /* r13 = argument */
        sp[3]  = (uint64_t)entry;                  /* r12 = entry (unused by iret but preserved) */
        sp[4]  = 0;                                /* r11 */
        sp[5]  = 0;                                /* r10 */
        sp[6]  = 0;                                /* r9 */
        sp[7]  = 0;                                /* r8 */
        sp[8]  = 0;                                /* rbp */
        sp[9]  = (uint64_t)arg;                    /* rdi = first arg (SysV ABI) */
        sp[10] = 0;                                /* rsi */
        sp[11] = 0;                                /* rdx */
        sp[12] = 0;                                /* rcx */
        sp[13] = 0;                                /* rbx */
        sp[14] = 0;                                /* rax */
        sp[15] = 0;                                /* int_no */
        sp[16] = 0;                                /* err_code */
        sp[17] = (uint64_t)entry;                  /* rip = user entry */
        sp[18] = GDT_USER_CODE | 3;                /* cs = ring 3 code */
        sp[19] = 0x202;                            /* rflags: IF set */
        sp[20] = user_rsp;                         /* rsp = user stack top */
        sp[21] = GDT_USER_DATA | 3;                /* ss = ring 3 data */
    }

    /* Initialize thread control block */
    t->threads[tid].id = tid;
    /* Non-insertable until the APC state is reset below (slot-reuse safety). */
    t->threads[tid].state = THREAD_FREE;
    t->threads[tid].rsp = (uint64_t)sp;
    t->threads[tid].stack_base = (uint8_t *)0; /* not kmalloc'd */
    t->threads[tid].stack_size = 0;
    t->threads[tid].parent_task = task_idx;
    t->threads[tid].exit_status = 0;
    t->threads[tid].join_tid = -1;
    t->threads[tid].event_blocked_on = (struct event *)0;
    t->threads[tid].priority        = sched_prio_to_nt((uint8_t)SCHED_PRIO_USER);
    t->threads[tid].base_priority   = t->threads[tid].priority;
    t->threads[tid].sched_prio      = (uint8_t)SCHED_PRIO_USER;
    t->threads[tid].sched_base_prio = (uint8_t)SCHED_PRIO_USER;
    memset(t->threads[tid].sched_pi_counts, 0,
           sizeof(t->threads[tid].sched_pi_counts));
    t->threads[tid].suspended_while_blocked = 0;
    t->threads[tid].rq_queued = 0;
    t->threads[tid].rq_prio   = 0;
    t->threads[tid].rq_cpu    = 0;
    t->threads[tid].rq_owner  = (run_queue_t *)0;
    t->threads[tid].rq_next   = (struct thread *)0;
    t->threads[tid].rq_prev   = (struct thread *)0;
    t->threads[tid].previous_mode = 0;  /* KernelMode: reused slot must not inherit a stale NT probe-gating flag */
    t->threads[tid].in_system_service = 0;  /* reused slot must not inherit a stale system-service flag */
#ifdef KERNEL_TESTS
    thread_utest_cap_reset(&t->threads[tid]);  /* nor a stale open capture write */
#endif
    t->threads[tid].impersonation_token = (void *)0;  /* no stale impersonation on slot reuse */
    fault_site_reset_thread(&t->threads[tid]);  /* no stale site marker on slot reuse */
    t->threads[tid].kernel_exception_list = (struct ki_exception_registration *)0;  /* no stale KI_TRY chain */
    thread_free_xsave(&t->threads[tid]);  /* no stale FPU/PKRU state on slot reuse */
    t->threads[tid].root_override = 0;
    t->threads[tid].pledge_pending = 0;

    /* Per-thread kernel stack ownership (for thread_free_stacks) */
    t->threads[tid].kernel_rsp = (uint64_t)(kstack + kstack_pages * 4096);
    t->threads[tid].kernel_stack_base = kstack;
    t->threads[tid].kernel_stack_pages = kstack_pages;

    /* Per-thread user stack ownership (for task_cleanup reclamation) */
    t->threads[tid].user_stack_va = ustack_va;
    t->threads[tid].user_stack_pages = ustack_pages;

    /* APC state: reset queues + region counters under the APC lock (same as
     * kthread_create -- clears any stale binding on a reused slot). */
    {
        uint64_t af;
        spin_lock_irqsave(&t->threads[tid].apc_lock, &af);
        apc_thread_init(&t->threads[tid].apc_state, t);
        t->threads[tid].kernel_apc_disable  = 0;
        t->threads[tid].special_apc_disable = 0;
        spin_unlock_irqrestore(&t->threads[tid].apc_lock, af);
    }
    /* APC state valid -- make schedulable + insertable. */
    thread_publish(&t->threads[tid], suspended);

    /* Register thread with Object Manager */
    ob_thread_create(&t->threads[tid], t->pid);
    /* Counted last: until then nothing runs it or finds it. */
    if (tid == t->num_threads)
        __atomic_store_n(&t->num_threads, tid + 1, __ATOMIC_RELEASE);
    if (!suspended)
        sched_enqueue_thread(&t->threads[tid]);

    klog(LOG_INFO, "sched",
         "uthread %u created in PID %u: kstack=0x%lx ustack=0x%lx-0x%lx teb=%p",
         (uint64_t)tid, (uint64_t)t->pid,
         (uint64_t)(uintptr_t)kstack,
         (uint64_t)ustack_va,
         (uint64_t)(ustack_va + user_stack_size),
         (uint64_t)(uintptr_t)t->threads[tid].teb);

    return (int)tid;
}

static int uthread_create_state(thread_entry_t entry, void *arg, uint32_t user_stack_size, int suspended)
{
    int tid;

    thread_change_begin();
    tid = uthread_build(entry, arg, user_stack_size, suspended);
    thread_change_end();
    return tid;
}

int uthread_create(thread_entry_t entry, void *arg, uint32_t user_stack_size)
{
    return uthread_create_state(entry, arg, user_stack_size, 0);
}

int thread_create_state(thread_entry_t entry, void *arg, uint32_t stack_size, int suspended)
{
    if (tasks[current_task].peb)
        return uthread_create_state(entry, arg, stack_size ? stack_size : USER_STACK_SIZE, suspended);
    return kthread_create_state(entry, arg, stack_size, suspended);
}

/* Legacy wrapper -- dispatches to uthread_create if task has PEB, else kthread_create */
int thread_create(thread_entry_t entry, void *arg, uint32_t stack_size)
{
    return thread_create_state(entry, arg, stack_size, 0);
}

void thread_wake_joiners(struct task *t, uint32_t tid)
{
    uint32_t j;

    if (!t)
        return;
    for (j = 0; j < t->num_threads && j < THREAD_MAX; j++) {
        if (t->threads[j].state == THREAD_BLOCKED &&
            t->threads[j].join_tid == (int32_t)tid) {
            t->threads[j].join_tid = -1;
            task_wake_thread(t, j);
        }
    }
}

void thread_exit(int32_t status)
{
    struct task *t = &tasks[current_task];
    struct thread *thr = &t->threads[current_thread];

    /* Store exit_status BEFORE publishing DEAD so a reader that observes DEAD
     * also observes the final status (a joiner reads status after seeing DEAD). */
    thr->exit_status = status;
#ifdef KERNEL_TESTS
    /* Same ordering rule as the status store, for the same reason: the
     * capture evidence is read while this thread's death is the current
     * event, not reconstructed later from a fence that may move. */
    task_utest_cap_note_thread_death(t, thr);
#endif
    /* Emit exit log BEFORE disabling interrupts and publishing DEAD so a
     * synchronous disk-log flush never runs after THREAD_DEAD is visible.
     * Keep interrupts masked across publication, rundown, and joiner wakeup
     * so preemption cannot strand a thread blocked in thread_join(). */
    klog(LOG_DEBUG, "sched", "Thread %u (task %u \"%s\") exited with status %d",
           (uint64_t)thr->id, (uint64_t)t->pid,
           t->name ? t->name : "?",
           (uint64_t)(uint32_t)status);
    __asm__ volatile("cli");

    /* Mark DEAD under the APC lock so the transition is atomic vs an in-flight
     * cross-thread KeInsertQueueApc (which rejects DEAD/FREE under the same
     * lock) -- no APC can be enqueued onto an exiting thread. */
    {
        uint64_t af;
        spin_lock_irqsave(&thr->apc_lock, &af);
        thr->state = THREAD_DEAD;
        spin_unlock_irqrestore(&thr->apc_lock, af);
    }
    /* Retire via shared path so owned mutexes, wait timers, and pins are
     * released on normal non-main thread exit just like forced termination. */
    sched_thread_retire(thr);
    /* Run RundownRoutine for any APCs still queued on the exiting thread. */
    apc_rundown_thread(thr);

    /* Mark thread object as temporary so it can be freed */
    ob_thread_mark_dead(t->pid, thr->id);

    /* Wake any thread in the same task blocked on thread_join(our tid). */
    thread_wake_joiners(t, thr->id);

    /* If this was the main thread (tid 0), the entire task dies */
    if (current_thread == 0) {
        task_exit(status);
        /* does not return */
    }

    KeLowerIrqlForced(PASSIVE_LEVEL, "thread_exit");

    /* Yield away forever */
    for (;;) {
        yield();
        __asm__ volatile("sti; hlt; cli");
    }
}

/* Free a dead thread's stacks: a ring-3 thread's separate kernel stack
 * (kernel_stack_pages > 0) and a kernel thread's own stack (stack_base). Both
 * are kstack_alloc runs; kstack_free restores the guard's leaf first. */
static void thread_free_stacks(struct thread *thr)
{
    /* Per-thread kernel stack of a user thread. The run's first page is the
     * guard, so it goes back through the shared helper that restores the
     * guard's direct-map leaf first -- freeing it raw would leave the guard
     * registered AND hand an unmapped frame to the PMM. */
    if (thr->kernel_stack_pages > 0 && thr->kernel_stack_base) {
        uthread_free_kernel_stack((uintptr_t)thr->kernel_stack_base,
                                  thr->kernel_stack_pages);
        thr->kernel_stack_base = (uint8_t *)0;
        thr->kernel_stack_pages = 0;
    }
    /* Kernel thread stack (kthread_create): kstack_alloc'd, whole pages. */
    if (thr->stack_base) {
        (void)kstack_free((uintptr_t)thr->stack_base, thr->stack_size / 4096u);
        thr->stack_base = (uint8_t *)0;
        thr->stack_size = 0;
    }
    thr->kernel_rsp = 0;
    /* A kernel-mode SEH (KI_TRY) chain head points at nodes ON this stack. Clear
     * it in the SHARED stack-free helper so EVERY teardown path -- thread_join's
     * direct call, thread_reap_kernel_slot, task_cleanup -- upholds the invariant
     * "no chain head outlives its stack." A thread killed inside KI_TRY runs no
     * cleanup handler (thread_exit/task_exit are noreturn), so without this the
     * dead TCB would retain a pointer into freed stack memory. */
    thr->kernel_exception_list = (struct ki_exception_registration *)0;
    thr->root_override = 0;
}

static void thread_reap_kernel_slot(struct task *t, uint32_t thread_id)
{
    struct thread *thr = &t->threads[thread_id];

#ifdef KERNEL_TESTS
    /* Emit any open-write evidence BEFORE the slot is advertised THREAD_FREE
     * below, for the same reason previous_mode and the KI_TRY chain are
     * cleared here: kthread_create scans locklessly for a FREE slot, so a new
     * tenant can take this one the instant it is published. Evidence read
     * after that point would be the next thread's, or gone. */
    test_usermode_cap_settle_dead_thread(t, thr);
    thread_utest_cap_reset(thr);
#endif
    thread_free_stacks(thr);
    thread_free_xsave(thr);
    /* Clear the NT probe-gating flag BEFORE publishing THREAD_FREE: a creator
     * (kthread_create) scans locklessly for THREAD_FREE, so any reusable-
     * lifetime field that gates security -- previous_mode gates ProbeFor*IfUser
     * -- must be reset before the slot is advertised, not after. */
    thr->previous_mode = 0;  /* KernelMode */
    thr->in_system_service = 0;  /* clear the system-service flag before THREAD_FREE:
                                  * a self-terminated thread (noreturn thread_exit) skips
                                  * ssdt_syscall_leave, so clear here so the reused slot
                                  * never misclassifies a later kernel fault as 0x3B */
    /* Release any impersonation token before the slot is advertised for reuse:
     * a thread that exited while impersonating (never called RevertToSelf) would
     * otherwise leak the token's reference and leave a stale pointer for the next
     * tenant. Exchange-then-deref mirrors RevertToSelf. */
    {
        ACCESS_TOKEN *imp = (ACCESS_TOKEN *)__atomic_exchange_n(
            &thr->impersonation_token, (void *)0, __ATOMIC_ACQ_REL);
        if (imp)
            PsDereferencePrimaryToken(imp);
    }
    /* Drop any kernel-mode SEH (KI_TRY) chain before advertising THREAD_FREE: a
     * thread killed while inside a KI_TRY body would otherwise leave a chain head
     * pointing at its now-freed kernel stack for the next tenant of this slot. The
     * nodes are stack-local (no ownership to release), so a plain clear suffices. */
    thr->kernel_exception_list = (struct ki_exception_registration *)0;
    thr->root_override = 0;
    /* Publish THREAD_FREE under the APC lock so a concurrent cross-thread
     * KeInsertQueueApc observes a consistent exiting/reaped state and rejects
     * (no APC enqueued onto a slot being reaped for reuse). */
    {
        uint64_t af;
        spin_lock_irqsave(&thr->apc_lock, &af);
        thr->state = THREAD_FREE;
        spin_unlock_irqrestore(&thr->apc_lock, af);
    }
    /* Defensive rundown: an exited thread runs rundown at thread_exit, so the
     * queues are normally empty here; a thread reaped without a prior exit
     * (FREE published directly) still gets its APCs runned-down before reuse. */
    apc_rundown_thread(thr);
    thr->rsp = 0;
    thr->stack_size = 0;
    thr->exit_status = 0;
    thr->join_tid = -1;
    thr->event_blocked_on = (struct event *)0;
    thr->priority = THREAD_PRIO_NORMAL;
    thr->base_priority = THREAD_PRIO_NORMAL;
    thr->parent_task = t->pid;

    while (t->num_threads > 1 &&
           t->threads[t->num_threads - 1].state == THREAD_FREE)
        t->num_threads--;
}

static void thread_join_reap(struct task *t, uint32_t thread_id)
{
    thread_change_begin();
    thread_reap_kernel_slot(t, thread_id);
    thread_change_end();
}

int32_t thread_join(uint32_t thread_id)
{
    struct task *t = &tasks[current_task];

    /* Validate thread ID */
    if (thread_id >= t->num_threads || thread_id == current_thread ||
        t->threads[thread_id].state == THREAD_FREE) {
        klog(LOG_DEBUG, "sched", "Invalid thread ID %u for join",
               (uint64_t)thread_id);
        return -1;
    }

    /* If target thread is already dead, return immediately */
    if (t->threads[thread_id].state == THREAD_DEAD) {
        int32_t status = t->threads[thread_id].exit_status;
        if (t->threads[thread_id].user_stack_pages == 0 &&
            t->threads[thread_id].teb == (void *)0) {
            thread_join_reap(t, thread_id);
        } else {
            thread_free_stacks(&t->threads[thread_id]);
            thread_free_xsave(&t->threads[thread_id]);
        }
        return status;
    }

    /* Block current thread until target exits.
     *
     * PUBLISH join_tid BEFORE THREAD_BLOCKED. thread_exit's scan matches on
     * (state == THREAD_BLOCKED && join_tid == its id), and x86-64 stores are
     * ordered, so any exiting thread that sees BLOCKED necessarily also sees
     * which tid this thread waits for. The reverse order left a window where
     * the target sampled BLOCKED beside a stale or cleared join_tid, skipped
     * this joiner, and left it asleep forever.
     *
     * This does NOT make registration atomic with the target's exit, and must
     * not be read as doing so: the liveness check above and these two stores
     * are still three unsynchronized steps, so a target that exits and scans
     * before THREAD_BLOCKED is published sees a non-blocked joiner, skips it,
     * and the joiner then blocks forever. Store ordering only constrains what
     * an observer that ALREADY sees BLOCKED can see; it cannot force the scan
     * to happen after it. That remaining window is the same pre-existing
     * publish-before-block class as the other wait primitives and is owned by
     * the scheduler's wait/wake transaction-locking work. */
    t->threads[current_thread].join_tid = (int32_t)thread_id;
    t->threads[current_thread].state = THREAD_BLOCKED;

    /* Yield away -- scheduler will skip us since we're THREAD_BLOCKED */
    yield();

    /* When we wake up, target thread has exited */
    {
        int32_t status = t->threads[thread_id].exit_status;
        if (t->threads[thread_id].user_stack_pages == 0 &&
            t->threads[thread_id].teb == (void *)0) {
            thread_join_reap(t, thread_id);
        } else {
            thread_free_stacks(&t->threads[thread_id]);
            thread_free_xsave(&t->threads[thread_id]);
        }
        return status;
    }
}

void thread_yield(void)
{
    yield();  /* Same mechanism -- INT 0x81 */
}

/* The page table a thread runs on: the one it asked for while inside a
 * firmware call, else its task's, else the kernel's. */
static uintptr_t sched_thread_root(uint32_t t, uint32_t th)
{
    uintptr_t root;

    if (th == SCHED_IDLE_TID)
        return vmm_get_kernel_cr3();
    root = (uintptr_t)__atomic_load_n(&tasks[t].threads[th].root_override, __ATOMIC_RELAXED);

    if (!root)
        root = tasks[t].cr3;
    return root ? root : vmm_get_kernel_cr3();
}

void sched_set_root_override(uint64_t root)
{
    struct thread *t = thread_current();

    if (t)
        __atomic_store_n(&t->root_override, root, __ATOMIC_RELAXED);
}

struct thread *thread_current(void)
{
    if (current_thread == SCHED_IDLE_TID)
        return &s_idle_thread;
    if (current_task >= num_tasks)
        return (struct thread *)0;
    if (current_thread >= tasks[current_task].num_threads)
        return (struct thread *)0;
    return &tasks[current_task].threads[current_thread];
}

#ifdef KERNEL_TESTS
/* ============================================================================
 * Site-targeted fault injection (test flavor only)
 *
 * Ownership split, and why it is this way:
 *   - fault_site_current is PER-THREAD. A task owns many independently
 *     scheduled threads, so a task-wide marker would let a sibling thread's
 *     allocation consume the single shot armed for this thread's site.
 *   - fault_site_arm is PER-TASK, holding the COMPLETE program (allocator +
 *     site) in one word. Nothing about site mode lives in per_cpu_data, so
 *     unlike the ordinal countdowns it does not inherit the documented
 *     "a migrating task does not trigger" caveat in include/kernel/smp.h.
 *
 * The claim is a compare-exchange, so exactly one allocation fires even if
 * threads on several CPUs reach the same site at once.
 * ========================================================================= */

uint32_t fault_site_enter(uint32_t site)
{
    struct thread *th = thread_current();
    uint32_t prev;

    if (!th)
        return FAULT_SITE_NONE;
    prev = th->fault_site_current;
    th->fault_site_current = site;
    return prev;
}

void fault_site_restore(uint32_t saved)
{
    struct thread *th = thread_current();

    if (th)
        th->fault_site_current = saved;
}

/* Valid participating allocator tags are 1..FI_ALLOC_COUNT. */
static int fault_site_tag_valid(uint32_t alloc_tag)
{
    return (alloc_tag >= 1u && alloc_tag <= FI_ALLOC_COUNT);
}

/* Which allocator OWNS each site. Every site is reached through exactly one
 * allocator, so an arm naming the other one could never be claimed -- it
 * would sit there looking armed while the test it belongs to concluded the
 * branch was covered. Validation is centralized here so the dispatcher, the
 * arm path, and any future site all agree on one mapping. Indexed by
 * FAULT_SITE_* id; entry 0 (FAULT_SITE_NONE) is deliberately 0 = no owner,
 * which is what makes "arm site NONE" an error rather than a silent
 * disarm-that-reports-success. */
static const uint32_t s_fault_site_owner[FAULT_SITE_MAX + 1] = {
    [FAULT_SITE_NONE]                = 0u,
    [FAULT_SITE_EXEC_ARGV_TABLE]     = FI_ALLOC_KMALLOC,
    [FAULT_SITE_EXEC_PRIVATE_FRAMES] = FI_ALLOC_PMM,
    [FAULT_SITE_PEB_FRAMES]          = FI_ALLOC_PMM,
    [FAULT_SITE_FORK_CHILD_PML4]     = FI_ALLOC_PMM,
    [FAULT_SITE_PE_NAME_MAP]         = FI_ALLOC_PMM,
};

/* Layer 1 for the site enum: appending a FAULT_SITE_* id without bumping
 * FAULT_SITE_MAX would size this table one short, and the new id would then
 * read owner 0 -- which fails CLOSED (fault_site_arm_set refuses a tag that
 * matches no allocator) but silently, so the site would look armable in
 * review and never fire. Pin the highest id to the bound instead; a new site
 * must update BOTH lines, and forgetting is a build error rather than a test
 * that quietly proves nothing. */
_Static_assert(FAULT_SITE_PE_NAME_MAP == FAULT_SITE_MAX,
               "append a FAULT_SITE_* id and bump FAULT_SITE_MAX together, "
               "then give it a row in s_fault_site_owner[]");

uint32_t fault_site_owner(uint32_t site)
{
    if (site > FAULT_SITE_MAX)
        return 0u;
    return s_fault_site_owner[site];
}

int fault_site_claim(uint32_t alloc_tag)
{
    struct task   *t  = task_current();
    struct thread *th = thread_current();
    uint32_t *slot, want, armed;

    if (!t || !th || th->fault_site_current == FAULT_SITE_NONE)
        return 0;
    if (!fault_site_tag_valid(alloc_tag))
        return 0;

    slot  = &t->fault_site_arm[FI_ARM_SLOT(alloc_tag)];
    want  = FI_ARM_PACK(alloc_tag, th->fault_site_current);
    armed = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (armed != want)
        return 0;

    /* Single shot: whoever wins the exchange owns the injection. */
    return __atomic_compare_exchange_n(slot, &armed, 0u, false,
                                       __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED) ? 1 : 0;
}

int fault_site_arm_set(uint32_t alloc_tag, uint32_t site)
{
    struct task *t = task_current();

    if (!t || !fault_site_tag_valid(alloc_tag))
        return -1;
    /* Fail CLOSED on anything that could not fire. FAULT_SITE_NONE and a
     * site owned by the other allocator are both rejected rather than
     * stored: accepting them would return success while installing nothing
     * claimable, and the caller's later "arm reads 0" consumed-check would
     * then certify a branch that never executed. */
    if (fault_site_owner(site) != alloc_tag)
        return -1;
    /* Only THIS allocator's slot moves: a live arm on the other allocator
     * is an independent program and must survive. */
    __atomic_store_n(&t->fault_site_arm[FI_ARM_SLOT(alloc_tag)],
                     FI_ARM_PACK(alloc_tag, site), __ATOMIC_RELEASE);
    return 0;
}

uint32_t fault_site_arm_peek(uint32_t alloc_tag)
{
    struct task *t = task_current();

    if (!t || !fault_site_tag_valid(alloc_tag))
        return 0u;
    return __atomic_load_n(&t->fault_site_arm[FI_ARM_SLOT(alloc_tag)],
                           __ATOMIC_ACQUIRE);
}

void fault_site_arm_clear(uint32_t alloc_tag)
{
    struct task *t = task_current();

    if (t && fault_site_tag_valid(alloc_tag))
        __atomic_store_n(&t->fault_site_arm[FI_ARM_SLOT(alloc_tag)], 0u,
                         __ATOMIC_RELEASE);
}
#endif /* KERNEL_TESTS */

/* ============================================================================
 * Priority management helpers (used by mutex priority inheritance)
 * ============================================================================ */

/* Permanently change a thread's NT priority (0..31, higher = urgent) and sync
 * its 40-level scheduler priority (0..39, 0 = highest) + run-queue bucket,
 * preserving any active priority-inheritance donations atomically under rq->lock. */
void thread_set_priority(uint32_t task_pid, uint32_t thread_id, uint32_t prio)
{
    (void)sched_set_thread_nt_priority(task_pid, thread_id, prio);
}

/* Temporarily boost effective priority (does NOT change base_priority).
 * Returns 1 if a donation was registered, 0 if target is invalid/dead. */
int thread_boost_priority(uint32_t task_pid, uint32_t thread_id, uint32_t new_prio)
{
    if (new_prio > THREAD_PRIO_REALTIME)
        return 0;
    return thread_boost_sched_priority(task_pid, thread_id,
                                       sched_prio_from_nt(new_prio));
}

/* Restore effective priority to base_priority (clears all PI donations). */
void thread_restore_priority(uint32_t task_pid, uint32_t thread_id)
{
    sched_restore_thread_priority(task_pid, thread_id);
}
