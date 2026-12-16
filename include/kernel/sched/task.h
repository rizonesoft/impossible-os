/* ============================================================================
 * task.h -- Kernel task/process and thread management
 *
 * Provides kernel and user-mode threads with cooperative and preemptive
 * scheduling. Supports fork, exec, waitpid, process cleanup, and
 * per-task kernel threads.
 *
 * Design:
 *   - Round-robin scheduler, cooperative + preemptive
 *   - Per-task kernel stack (8 KiB) + optional user stack (16 KiB)
 *   - Per-task thread list (threads share PID/address space)
 *   - Context switch via interrupt frame swapping
 *   - PID 0 = idle/main thread (uses the boot stack)
 *   - Tasks that return from their entry function are marked DEAD
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/boot_init.h"
#include "kernel/atomic.h"     /* atomic_t utest_capture_seq */
#include "kernel/sched/apc.h"     /* KAPC_STATE per-thread APC queues */
#include "kernel/sched/ktimer.h"  /* kernel_timer_t + KDPC per-thread wait timer */
#include "kernel/sched/spinlock.h"
#include "kernel/sched/sched.h"   /* 40-level O(1) priority run queues */
#include "kernel/sched/event.h"   /* event_t exit_event on struct task */
#include "kernel/sched/workqueue.h" /* work_item_t reap_work on struct task */
#include "kernel/sched/mutex.h"   /* mutex_t environ_lock (env is thread-context only) */
#include "kernel/ipc/signal.h"
#include "kernel/ob/handle_table.h"
#include "kernel/task_limits.h"   /* rlimit_t, RLIM_NLIMITS, RLIMIT_* */
#include "kernel/quota/quota.h"   /* quota_block_t, quota_absorb_record_t */
#include "kernel/quota/quota_policy.h" /* quota_policy_t (ProcessQuotaLimits) */
#include "kernel/sched/syscall.h" /* FAULT_SITE_* ids for the site-targeted
                                   * fault-injection helpers below. syscall.h
                                   * pulls only kernel/types.h, so this adds
                                   * no include cycle. */

/* ---- Site-targeted fault-injection allocator tags ----
 * Declared above struct task because the arm array below is sized by
 * FI_ALLOC_COUNT. Each allocator that participates in site targeting owns
 * its own arm slot, mirroring the per-allocator ordinal countdowns, so
 * arming one allocator's program never disturbs another's. */
#define FI_ALLOC_KMALLOC  ((uint32_t)FAULT_ALLOC_KMALLOC)
#define FI_ALLOC_PMM      ((uint32_t)FAULT_ALLOC_PMM)
#define FI_ALLOC_COUNT    2u   /* number of participating allocators */
#define FI_ALLOC_SHIFT    24u  /* site ids occupy the low 24 bits   */

/* Tags are 1-based so 0 stays "no allocator"; the array is 0-based. */
#define FI_ARM_SLOT(alloc)       ((uint32_t)(alloc) - 1u)
#define FI_ARM_PACK(alloc, site) \
    ((((uint32_t)(alloc)) << FI_ALLOC_SHIFT) | ((uint32_t)(site)))

/* Forward declaration: kernel-mode SEH (KI_TRY/KI_EXCEPT) registration chain
 * head lives in struct thread. Full type in kernel/except.h; forward-declared
 * here so task.h stays free of the exception-ABI include. */
struct ki_exception_registration;

/* Task states */
#define TASK_RUNNING    0   /* currently on the CPU */
#define TASK_READY      1   /* runnable, waiting for scheduler */
#define TASK_DEAD       2   /* finished, awaiting cleanup */
#define TASK_BLOCKED    3   /* waiting on I/O or event */
#define TASK_WAITING    4   /* blocked on waitpid */

/* Thread states */
#define THREAD_RUNNING  0
#define THREAD_READY    1
#define THREAD_DEAD     2
#define THREAD_BLOCKED  3   /* blocked on join */
#define THREAD_FREE     4   /* slot reaped by thread_join, safe to reuse */

/* Limits */
#define TASK_MAX         32          /* max concurrent tasks */
#define THREAD_MAX       16          /* max threads per task */
/* Per-process current-directory cap. Pinned equal to VFS_MAX_PATH by a
 * _Static_assert in task.c so cwd strings never truncate at the VFS boundary. */
#define TASK_CWD_MAX     512
#define THREAD_STACK_SIZE 8192       /* 8 KiB per thread stack */

/* Usermode-capture open-write lifecycle, stored in
 * struct thread's utest_cap_state. A write is ARMED to OPEN only when it is
 * genuinely capturing, and every write settles EXACTLY ONCE -- by its own
 * capture_end, by a budget CUT, or by an ABANDON at teardown. The three-state
 * shape (rather than a bare flag) is what makes "settled exactly once"
 * checkable: a settle path that finds a state other than OPEN knows another
 * path already claimed the write and must not emit a second record for it. */
#define UTEST_CAP_THREAD_IDLE    0u  /* no capture write in flight */
#define UTEST_CAP_THREAD_OPEN    1u  /* armed: a capturing write() is in flight */
#define UTEST_CAP_THREAD_SETTLED 2u  /* accounted for; no further record is owed */

/* How a thread carrying an OPEN capture write stopped existing, snapshotted
 * at the death transition itself. FENCED means the launcher's end-of-binary
 * reap fence was already latched, which is a deliberate teardown of an
 * outliving descendant and is exempt on the host exactly as today's
 * owner-wide reap behavior is. KILLED means it died with no fence in force --
 * the payload is genuinely lost, and that is the case section 54 exists to
 * surface, so the host REFUSES it. */
#define UTEST_CAP_DEATH_NONE     0u
#define UTEST_CAP_DEATH_KILLED   1u
#define UTEST_CAP_DEATH_FENCED   2u
#define TASK_STACK_SIZE  8192        /* 8 KiB per kernel task stack */
#define USER_STACK_SIZE  16384       /* 16 KiB per user task stack */
#define SCHED_QUANTUM    5           /* ticks per time slice (50ms at 100Hz) */

#ifdef KERNEL_TESTS
/* Ticks charged to the running slice; SCHED_QUANTUM or more means expired. */
uint32_t sched_test_slice_ticks(void);
#endif

/* ---- Ring-3 test harness self-report (SYS_TEST_REPORT, syscall 48) ----
 *
 * A test binary's exit code carries exactly two outcomes (0 = no failures,
 * 77 = the whole binary was skippable), so a binary that skipped ONE of its
 * sub-tests and passed the rest had nowhere to say so: the launcher classed
 * it PASS with zero skips in TAP / JUnit XML / JSON while the serial log
 * showed the [SKIP] line. This record is the third outcome's channel.
 *
 * SKIP BLOCKS, NOT SUB-TESTS: one UTEST_SKIP guards a block that may contain
 * several assertions, so `skip_blocks` counts skip SITES taken, and is never
 * comparable to the assertion counts beside it. The two are separate
 * dimensions and the artifacts report them as such.
 *
 * FAIL-CLOSED: every field is ring-3 supplied. `state` is the kernel's own
 * verdict on the submission and is the only field a consumer may trust
 * before checking; INVALID means the binary contradicted itself and the
 * launcher escalates it to FAIL rather than dropping the counts silently.
 * NONE (the zero value, so a fresh or recycled slot degrades correctly) is
 * the legacy exit-code-only path every non-reporting binary stays on. */
#define TASK_UTEST_REPORT_NONE    0u  /* never submitted -- legacy behaviour  */
#define TASK_UTEST_REPORT_VALID   1u  /* submitted once, within bounds        */
#define TASK_UTEST_REPORT_INVALID 2u  /* contradicted itself -- escalate FAIL */
/* Transient: one submitter has CLAIMED the single-submission slot with an
 * atomic compare-exchange and is filling the counts. Any second submitter
 * loses that exchange and invalidates the record, so "exactly once" holds
 * even with several user threads in the same process -- a check-then-set
 * would let two threads both observe NONE and let the last writer win,
 * quietly replacing a skip-bearing report with a zero-skip one. A record
 * still reading CLAIMED at reap means the submitter died mid-write; the
 * launcher treats that as INVALID, fail-closed. */
#define TASK_UTEST_REPORT_CLAIMED 3u
/* Per-binary ceiling on any single reported count. A real binary reports
 * tens to low thousands of assertions; this bound exists so a malicious or
 * corrupt count cannot wrap the launcher's 32-bit aggregates. Three counts
 * per binary, TASK_MAX binaries, all at the cap still sum well inside
 * uint32_t (3 * 32 * 1e6 < 2^32), which is what makes the aggregation safe
 * without per-add overflow checks. */
#define TASK_UTEST_REPORT_MAX     1000000u
/* Separate, far smaller ceiling on the SKIP-BLOCK count, because that one
 * is not merely an aggregate -- the launcher emits a TAP point, a JUnit
 * <testcase> and a JSON record per skip block, so this count governs
 * ARTIFACT FAN-OUT, not just arithmetic. At the assertion ceiling above a
 * single binary could demand three million log records, exhaust the run's
 * wall clock and push every later binary's result off the end of the log:
 * a denial of service dressed up as honest reporting. Real binaries take a
 * handful of skip sites; 256 is already generous. Over the bound the
 * report is REFUSED, never clamped -- a clamped count is a wrong number
 * that still looks like a measurement. */
#define TASK_UTEST_REPORT_SKIP_MAX 256u

/* KERNEL_TESTS-only, and the guard is load-bearing rather than tidy: the
 * only consumer is the user-mode test launcher, which is itself
 * test-flavor. Left unguarded, the record added 16 bytes to every one of
 * the TASK_MAX task slots in a PRODUCTION kernel and shifted the slot
 * stride modulo the cache line, so adjacent slots stopped sharing line
 * phase -- a real layout cost for a facility a release build can never
 * use, and a direct contradiction of this section's own claim that the
 * release flavor pays nothing. */
#ifdef KERNEL_TESTS
struct task_utest_report {
    uint32_t asserts_passed;  /* UTEST_ASSERT calls that held    */
    uint32_t asserts_failed;  /* UTEST_ASSERT calls that did not */
    uint32_t skip_blocks;     /* UTEST_SKIP sites taken          */
    uint32_t state;           /* TASK_UTEST_REPORT_*             */
};

/* Per-invocation loader evidence, bound to the CHILD that produced it.
 *
 * Every field here was a file-scope static in test_usermode.c, cleared by
 * the launcher before each spawn and read back after the wait. That pairing
 * carried no invocation identity, so the whole never-ran-versus-failed
 * classification rested on it holding -- and it held only because of the
 * single-dispatch invariant (one global current_task, APs do not run
 * scheduled tasks), never because of the atomics the old comments credited
 * for it. A late store from a force-killed loader therefore landed after
 * the launcher had already reset the flags for the NEXT binary, changing
 * THAT binary's verdict. Living in the child's own slot, the evidence
 * cannot outlive its invocation no matter which CPU stored it.
 *
 * The two INPUTS are armed by the constructor before the task is published
 * (num_tasks++), matching the capture fields beside them: once the spawn
 * call returns, the loader may already be running.
 *
 * frame_adopted and entered_user are NOT the same claim and must not be
 * collapsed into one bit. The scheduler can only witness that it SELECTED
 * the published exec frame; TSS, CR3, GS, swapgs and the iretq itself all
 * still follow, so a failure anywhere in that remaining return path would
 * leave an "entered ring 3" bit set for an image that never executed a
 * single CPL3 instruction -- reporting a loader or scheduler fault as a
 * hung user test. entered_user is therefore recorded where ring-3
 * execution is PROVEN rather than predicted (a syscall arriving with CS
 * RPL 3), and frame_adopted is named for exactly what it observes. */
struct task_utest_loader {
    /* Armed before publication; read by the loader once scheduled in. */
    const char    *test_path;         /* binary this invocation must load   */
    const uint8_t *expect_digest;     /* frozen SHA-256, NULL = plan lost   */
    /* Written by the loader task into its OWN slot; read by the launcher
     * after the child is dead and before task_cleanup. */
    uint32_t       stage_fault;       /* exited before reaching ring 3      */
    uint32_t       reached_exec;      /* got as far as the task_exec call   */
    uint32_t       identity_mismatch; /* on-disk bytes left the plan behind */
    /* Written by the kernel about the child, not by the child. */
    uint32_t       frame_adopted;     /* scheduler took the published frame */
    uint32_t       entered_user;      /* a syscall arrived from CPL 3       */
};
#endif /* KERNEL_TESTS */

/* Load-bearing coupling, not a restatement of the value: a fresh or recycled
 * task slot is zero-filled, and that zero MUST read as "never reported" so an
 * uninitialized TCB degrades to the legacy path instead of presenting a
 * zero-count VALID report the launcher would believe. */
_Static_assert(TASK_UTEST_REPORT_NONE == 0,
               "a zeroed TCB must read as never-reported");
/* Mutual distinctness is load-bearing, not cosmetic: the two
 * compare-exchanges in the dispatcher and the CLAIMED-to-INVALID mapping
 * in the launcher all key off these four values differing. Pinned at
 * COMPILE time rather than by a runtime suite -- a test comparing
 * constants to each other cannot fail unless someone edits both halves,
 * so it verifies nothing while inflating the assertion count. */
_Static_assert(TASK_UTEST_REPORT_VALID != TASK_UTEST_REPORT_NONE &&
               TASK_UTEST_REPORT_INVALID != TASK_UTEST_REPORT_NONE &&
               TASK_UTEST_REPORT_VALID != TASK_UTEST_REPORT_INVALID &&
               TASK_UTEST_REPORT_CLAIMED != TASK_UTEST_REPORT_NONE &&
               TASK_UTEST_REPORT_CLAIMED != TASK_UTEST_REPORT_VALID &&
               TASK_UTEST_REPORT_CLAIMED != TASK_UTEST_REPORT_INVALID,
               "the four report states must be mutually distinguishable");
_Static_assert(TASK_UTEST_REPORT_SKIP_MAX < TASK_UTEST_REPORT_MAX,
               "the artifact-fan-out bound must be tighter than the wrap bound");

/* Reset to the legacy (never-reported) state. Called by every task
 * constructor: task slots are monotonic today, but each constructor already
 * scrubs the fields a recycled slot could otherwise inherit, and a report is
 * per-process -- a fork must NOT inherit the parent's submission, or the
 * child's own UTEST_END would read as the forbidden second call. */
#ifdef KERNEL_TESTS
static inline void task_utest_report_reset(struct task_utest_report *r)
{
    r->asserts_passed = 0;
    r->asserts_failed = 0;
    r->skip_blocks    = 0;
    r->state          = TASK_UTEST_REPORT_NONE;
}
/* Constructors call THIS, never the helper directly: in the release
 * flavor the member does not exist, so `&t->utest_report` would not even
 * compile. The macro keeps every constructor reading identically in both
 * flavors while the release build resolves it to nothing. */
#define TASK_UTEST_REPORT_RESET(tp) task_utest_report_reset(&(tp)->utest_report)
#else
#define TASK_UTEST_REPORT_RESET(tp) ((void)0)
#endif /* KERNEL_TESTS */

/* Exec argument (argv/envp) ingestion caps for the exec argument-handoff
 * feature. These are EARLY sanity bounds; the BINDING limit is that the exact
 * serialized argv frame must fit USER_STACK_SIZE (enforced by argv_frame_bytes()
 * in the SYS_EXEC path) -- a single ARG_STRING_MAX string cannot actually fit a
 * 16 KiB stack and is rejected there. ARG_ARGC_MAX is bounded so the kernel-side
 * temporary argv-address array (kmalloc'd, argc*8 bytes) stays <= 4 KiB. */
#define ARG_ARGC_MAX     511u        /* max argv entries: (n+1)*sizeof(char*) stays
                                      * <= 4 KiB so the pointer array + the SYS_EXEC
                                      * snapshot array are single kmalloc slots (same
                                      * bound + rationale as ENV_MAX_ENTRIES). */
#define ARG_STRING_MAX   4096u       /* max single argv/envp string bytes incl NUL (one
                                      * kmalloc snapshot slot; also caps a runaway scan
                                      * for a missing NUL. A single exec arg this large is
                                      * already beyond any realistic use, and the exact
                                      * argv frame must fit the 16 KiB user stack anyway). */
#define ARG_MAX          262144u     /* max aggregate argv+envp bytes (Linux-parity ceiling;
                                      * the binding argv limit is the 16 KiB frame check). */
/* Fixed user-stack overhead the argv frame needs beyond argv_frame_bytes() (which
 * already accounts for the string-area + argc parity pads). This is EXACTLY the
 * builder's fixed block: AT_RANDOM (16 B) + auxv (16 pairs * 16 B = 256 B) + the
 * envp NULL terminator (8 B) = 280 B. It must equal that exactly: a larger value
 * wrongly rejects a maximal argv frame that fits USER_STACK_SIZE; a smaller one
 * risks a stack overwrite. Keep in lockstep with the auxv pair count in the
 * task_exec frame builder. SYS_EXEC and the builder both add it to argv_frame_bytes. */
#define ARGV_FRAME_RESERVE 280u

/* Per-thread user stack layout for secondary threads (created by uthread_create).
 * The MAIN thread's user stack is at USER_ELF_END - USER_STACK_SIZE (0x8FC000).
 * Secondary thread stacks are placed below the TEB region, each in the highest
 * free range; with the default size and no forked thread, that is:
 *   0x7FFB0000 = USER_THREAD_STACK_BASE (the TEBs are above it)
 *   tid 1: [0x7FFAC000 .. 0x7FFB0000)  (16 KiB)
 *   tid 2: [0x7FFA8000 .. 0x7FFAC000)
 *   ... */
#define USER_THREAD_STACK_BASE  0x7FFB0000ULL
/* The first page of the TLS expansion array. */
#define TLS_EXPANSION_VA_BASE   0x7FFD0000ULL

/* Lowest user thread stack VA: USER_THREAD_STACK_BASE - THREAD_MAX * USER_STACK_SIZE.
 * Must not overlap with: USER_ELF range (0x800000-0x900000), main user stack
 * (0x8FC000-0x900000), or the TEBs (0x7FFB0000-0x7FFDC000). */
#define USER_THREAD_STACK_LOWEST \
    (USER_THREAD_STACK_BASE - (uint64_t)THREAD_MAX * USER_STACK_SIZE)

_Static_assert(USER_THREAD_STACK_BASE < TLS_EXPANSION_VA_BASE,
    "USER_THREAD_STACK_BASE must be below the TEBs");
_Static_assert(USER_THREAD_STACK_LOWEST < USER_THREAD_STACK_BASE,
    "USER_THREAD_STACK_LOWEST must be below BASE (not wrapped)");
_Static_assert(USER_THREAD_STACK_LOWEST > 0x1000000ULL,
    "USER_THREAD_STACK_LOWEST must be well above kernel region");

/* Thread priority range.
 * Higher value = higher priority.  Default = THREAD_PRIO_NORMAL.
 * The scheduler always picks the highest-priority READY thread.
 * Priority inheritance temporarily boosts a lock owner to match its
 * highest-priority waiter; the original is stored in base_priority. */
#define THREAD_PRIO_IDLE     0   /* idle / background tasks only */
#define THREAD_PRIO_LOW      8   /* below-normal */
#define THREAD_PRIO_NORMAL  16   /* default for all new threads */
#define THREAD_PRIO_HIGH    24   /* above-normal */
#define THREAD_PRIO_REALTIME 31  /* top -- interrupt-like priority */

/* Saved CPU context (callee-saved registers only for cooperative switch) */
struct task_context {
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rip;       /* return address (where to resume) */
};

/* Thread entry function type */
typedef void (*thread_entry_t)(void *arg);

/* Thread Control Block -- schedulable unit within a task */
struct thread {
    uint32_t    id;             /* thread ID (unique within parent task) */
    uint32_t    state;          /* THREAD_RUNNING, THREAD_READY, etc. */
    uint64_t    rsp;            /* saved stack pointer (interrupt frame) */
    uint8_t    *stack_base;     /* lowest usable byte of a kstack_alloc run (direct-map VA, guard below) */
    uint32_t    stack_size;     /* allocated stack size in bytes */
    uint32_t    parent_task;    /* index into tasks[] (owning task) */
    int32_t     exit_status;    /* exit status (set on THREAD_DEAD) */
    int32_t     join_tid;       /* thread we're waiting on (-1 = none) */
    struct event *event_blocked_on; /* event whose queue holds this thread (event.c);
                                     * what makes a queue entry belong to a live wait */
    struct mutex *mutex_blocked_on; /* mutex whose wait queue holds this thread (mutex.c) */
    struct mutex *held_mutex_head;  /* intrusive list of mutexes owned by this thread */
    struct semaphore *sem_blocked_on; /* semaphore whose wait queue holds this thread */
    struct thread *wait_next;       /* intrusive overflow wait queue link (event/sem) */
    struct thread *wait_prev;       /* intrusive overflow wait queue back-link */
    kernel_timer_t wait_timer;      /* per-thread monotonic deadline timer (retirement-safe) */
    KDPC        wait_dpc;           /* DPC paired with wait_timer (initialized once) */
    uint8_t     wait_dpc_inited;    /* 1 once wait_dpc is initialized; avoids clobbering queued link */
    volatile uint8_t wait_timed_out;/* set by wait_dpc when deadline fires */
    volatile uint8_t wait_outcome;  /* THREAD_WAIT_* atomic signal-vs-timeout outcome */
    volatile uint8_t wait_notified; /* set by subscribed object signal in multi-wait */
    volatile uint8_t wait_any_claimed; /* atomic 0->1 gate: at most one direct WaitAny mutex handoff */
    volatile uint8_t mutex_handed_off; /* set by mutex_unlock direct handoff for untimed waiters */
    uint8_t     wait_subs_heap;     /* 1 if wait_subs was kmalloc'd (overflow past 16-slot pool) */
    uint32_t    wait_gen;           /* monotonic per-thread wait generation */
    uint32_t    wait_dpc_gen;       /* generation armed on wait_timer/wait_dpc */
    uint64_t    wait_seq;           /* arrival sequence for fair FIFO mutex/multi arbitration */
    uint64_t    wait_deadline_ns;   /* monotonic deadline in ns (0 = infinite) */
    struct sched_wait_sub *wait_subs; /* active multi-wait subscription array */
    uint32_t    wait_sub_count;     /* number of active subscriptions in wait_subs */
    spinlock_t  wait_subs_lock;     /* guards wait_subs/wait_sub_count for cross-thread PI */
    void       *wait_pinned_objs[64]; /* pinned Ob bodies held across an NT wait */
    uint32_t    wait_pinned_count;  /* count of pinned Ob bodies (released on retire) */
    /* Cancellation-safe private task/fork construction record (unwound exactly
     * once by task_abort_create_txn() if this thread is retired mid-create). */
    struct {
        volatile uint8_t active;
        uint8_t  job_joined;
        uint8_t  quota_inited;
        uint8_t  unveil_inited;
        uint8_t  ht_inited;
        uint8_t  ob_proc_registered;
        uint8_t  ob_thr_registered;
        uint8_t  filter_attached;
        uint32_t slot;
        int32_t  caller_handle;
        void    *caller_po;
        uint8_t *kstack;
        void    *token;
        void    *filter;
        uintptr_t cr3;
    } create_txn;
    uint8_t     pledge_pending; /* a fine handler-side pledge check on THIS thread
                                 * flagged a violation; the dispatch tail terminates
                                 * on this (not the NTSTATUS value, which an audit
                                 * hook may also return). Per-thread so a sibling's
                                 * tail cannot consume this thread's provenance. */
    /* --- Suspend / resume --- */
    uint32_t    suspend_count;  /* >0 = suspended (NtSuspendThread/NtResumeThread) */
    uint8_t     suspended_while_blocked; /* 1 if suspended while already in a sync wait */
    /* --- Priority (for priority-aware scheduler and PI) --- */
    uint32_t    priority;       /* NT compatibility effective priority (0..31, higher = urgent) */
    uint32_t    base_priority;  /* NT compatibility base priority (0..31) */
    uint8_t     sched_prio;     /* scheduler effective priority (0 = highest, 39 = idle) */
    uint8_t     sched_base_prio;/* scheduler base priority before any PI boost */
    uint32_t    sched_pi_counts[SCHED_PRIO_LEVELS]; /* active PI donation counts per level */
    uint8_t     rq_queued;      /* 1 if currently linked in a run_queue_t */
    uint8_t     rq_prio;        /* priority level currently linked in (when rq_queued) */
    uint32_t    rq_cpu;         /* CPU run queue index (when rq_queued) */
    struct run_queue *rq_owner; /* owning run_queue_t instance (NULL when not queued) */
    struct thread *rq_next;     /* intrusive doubly-linked FIFO next */
    struct thread *rq_prev;     /* intrusive doubly-linked FIFO prev */
    /* --- Per-thread kernel stack (for TSS.rsp0 on ring-3 threads) --- */
    uint64_t    kernel_rsp;     /* top of this thread's kernel stack; 0 = kernel thread (no rsp0 switch) */
    uint8_t    *kernel_stack_base;  /* ring-3 thread's kstack_alloc run (lowest usable byte); NULL = none */
    uint32_t    kernel_stack_pages; /* usable pages of that run; 0 = no separate kernel stack */
    /* --- Per-thread user stack (for ring-3 threads created by uthread_create) --- */
    uintptr_t   user_stack_va;  /* user-space VA of this thread's stack; 0 = kernel thread */
    uint32_t    user_stack_pages; /* number of PMM pages mapped for user stack; 0 = none */
    uint32_t    _ustack_pad;    /* alignment padding */
    /* --- Per-thread TEB (for ring-3 threads; Win32 requires one TEB per thread) --- */
    void       *teb;            /* TEB * in user address space; NULL for kernel threads */
    uint64_t    kernel_gs_base; /* MSR 0xC0000102 value for this thread's TEB; 0 for kernel threads */
    /* --- APC state (kernel/sched/apc.h) --- */
    KAPC_STATE  apc_state;          /* per-thread APC queues + pending flags */
    KAPC_STATE  saved_apc_state;    /* swap target for a future KeStackAttachProcess (field only;
                                     * the attach API itself is deferred -- needs CR3 switching) */
    int32_t     kernel_apc_disable; /* critical-region nesting: blocks NORMAL kernel APCs */
    int32_t     special_apc_disable;/* guarded-region nesting: blocks ALL kernel APCs */
    spinlock_t  apc_lock;           /* guards apc_state queues + the DEAD/FREE insert race */
    /* --- NT previous mode (SSDT probe gating) --- */
    uint32_t    previous_mode;      /* 0 = KernelMode, 1 = UserMode; set at syscall entry.
                                     * Per-thread so a Zw kernel call on one CPU cannot clear
                                     * another CPU's user-syscall probe flag. Zero-init (a fresh
                                     * kernel thread defaults to KernelMode). */
    uint32_t    in_system_service;  /* 1 while a user-originated system service runs on this
                                     * thread: set at the true ring-3 -> ring-0 syscall entry
                                     * (SYSCALL fast path + INT 0x2E), cleared at exit. A plain
                                     * store, not a ++/-- RMW -- a thread runs one syscall at a
                                     * time (kernel code never issues SYSCALL/INT 0x2E), so the
                                     * flag never nests, and the store matches previous_mode's SMP
                                     * profile exactly (same global-cursor caveat, no lost-update
                                     * risk). Distinct from previous_mode, which zw_dispatch forces
                                     * to KernelMode for nested Zw calls -- this flag is NOT touched
                                     * by Zw, so a fault inside a nested Zw within a user syscall
                                     * still reads 1. Consumed by ki_kernel_bugcheck_code() to pick
                                     * 0x3B SYSTEM_SERVICE_EXCEPTION vs 0x1E. Reset to 0 at every
                                     * slot reuse (with previous_mode). Zero-init. */
    uint8_t     in_audit;           /* 1 while this thread is running a syscall-audit hook;
                                     * per-thread (migration-safe) recursion guard so a hook's
                                     * own syscall is not itself re-audited. Zero-init. */
#ifdef KERNEL_TESTS
    uint32_t    fault_site_current; /* FAULT_SITE_* this thread is executing right now;
                                     * FAULT_SITE_NONE when outside every annotated site.
                                     * PER-THREAD, not per-task: a task owns many
                                     * independently scheduled threads, so a task-wide
                                     * marker would let a sibling's allocation consume the
                                     * single-shot injection armed for this thread's site
                                     * (same hazard pledge_pending above is per-thread for).
                                     * Follows the thread across CPU migration by
                                     * construction. Zero-init. KERNEL_TESTS-only. */
    /* --- Usermode-capture open-write evidence ---
     *
     * A write() staging fewer than one chunk emits NOTHING until its final
     * flush, so a thread killed inside the write loop used to leave no
     * record at all: no `wr` group for the host to leave open, and an
     * artifact that still claimed byte-exactness for that owner. These
     * fields are the evidence that makes such a write visible.
     *
     * PER-THREAD, not per-task, and that is load-bearing: the capture ctx
     * lives on the writing thread's own stack precisely so two threads of
     * one task can be inside their own write() concurrently
     * (include/kernel/test/test_usermode.h). A task-wide flag would let one
     * thread's capture_end settle a sibling's open write.
     *
     * The normal path writes these ONLY from the owning thread (arm at
     * test_usermode_capture_start, settle at test_usermode_capture_end), so
     * two plain stores per write buy the whole feature and no record is
     * emitted unless a write was genuinely abandoned. Measured on one suite
     * run before choosing: the alternative shape -- a write-start record per
     * non-empty write -- costs +1427 records against 1531 emitted (+93.2%)
     * and +44% total serial bytes, which is what ruled it out.
     *
     * `utest_cap_death` is snapshotted at the ACTUAL death transition
     * rather than derived at reap: the launcher latches the owner's reap
     * fence BEFORE it kills, so any later teardown that re-read the fence
     * would label a thread killed long before the fence as `fenced` and
     * hand it the very owner-wide exemption section 54 exists to remove.
     * Zero-init. KERNEL_TESTS-only. */
    uint8_t     utest_cap_state;      /* UTEST_CAP_THREAD_* below */
    uint8_t     utest_cap_has_wid;    /* 1 once this write reached the wire */
    uint8_t     utest_cap_death;      /* UTEST_CAP_DEATH_* below */
    uint32_t    utest_cap_wid;        /* the write's `wr` identity, when it has one */
    uint32_t    utest_cap_gen;        /* capture run generation at arm time */
    uint32_t    utest_cap_stop_epoch; /* owner's stop epoch at arm time */
    uint32_t    utest_cap_death_epoch; /* owner's stop epoch AT DEATH, not at reap */
#endif
    uint8_t     in_knf_trace;       /* 1 while this thread is running the KNF publish
                                     * observability bridge; recursion guard so a klog/ETW
                                     * path that re-publishes a KNF state cannot recurse.
                                     * Acquired/released via atomic exchange in knf.c: the
                                     * global scheduler cursor can alias one thread across
                                     * CPUs, so a plain set/clear could tear. Zero-init. */
    /* --- Kernel-mode SEH (KI_TRY/KI_EXCEPT) --- */
    struct ki_exception_registration *kernel_exception_list; /* newest-first chain of active
                                     * KI_TRY registrations on THIS thread's kernel stack; NULL =
                                     * no guard active. Follows the thread across CPU migration.
                                     * ki_raise_kernel_exception walks it in fault context after
                                     * snapshotting thread_current() once and validating the trap
                                     * RSP against this thread's stack bounds. Zero-init; reset to
                                     * NULL on thread-slot (re)creation (a leaked node would point
                                     * at freed stack). Mutated only by the owning thread. */
    /* --- Impersonation (SRM token assignment) --- */
    void       *impersonation_token; /* ACCESS_TOKEN *; thread-level override, NULL = use the
                                      * owning task's primary token. Swapped only by the current
                                      * thread (ImpersonateSelf/RevertToSelf) via __atomic exchange
                                      * so a future effective-token reader never sees a torn ptr.
                                      * MUST be reset to NULL on thread-slot (re)creation -- a stale
                                      * pointer from a prior tenant would silently impersonate. */
    /* --- Per-thread FPU/SIMD + PKRU state (lazy XSAVE) --- */
    void       *xsave_area;     /* 64-byte-aligned XSAVE buffer; NULL = not yet allocated */
    uint32_t    xsave_pages;    /* PMM page count for xsave_area (0 when NULL) */
    uint32_t    pkru;           /* per-thread PKRU value (0x55555554 default when PKU enabled) */
    uint8_t     fpu_used;       /* 1 = this thread has an allocated, active XSAVE buffer */
    uint8_t     _fpu_pad[7];
    uint64_t    root_override;  /* page table this thread runs on instead of its task's, while it
                                 * is inside a firmware call; 0 = none. Written only by the thread
                                 * itself (sched_set_root_override), read by the context switch.
                                 * Reset on thread-slot (re)creation. */
};

/* --- Process accounting: job baseline and coherent sampling ---------------
 * Both structs carry the SAME cumulative metrics in the SAME order, because a
 * baseline is nothing but a sample taken at join time and every consumer
 * subtracts one from the other. Keeping them as two named types (rather than
 * one aliased everywhere) is what keeps `job_acct_base` from being mistaken for
 * a live reading -- the subtraction is the whole point of the field. */
struct task_acct_base {
    uint64_t user_time_ns;
    uint64_t kernel_time_ns;
    uint64_t io_read_count;
    uint64_t io_read_bytes;
    uint64_t io_write_count;
    uint64_t io_write_bytes;
    uint64_t io_other_count;
    uint64_t io_other_bytes;
    /* Carried here too, so a membership-interval delta covers EVERY metric a
     * direct sample reports. Omitting them made the two views disagree: a job
     * could report its members' CPU and I/O while silently losing their wakeup
     * and timer activity, which is exactly the battery/health signal the
     * section exists to feed. */
    uint64_t wakeup_count;
    uint64_t timer_create_count;
};

/* One process's cumulative metrics read under a SINGLE timestamp, so a policy
 * consumer can divide two samples into a rate itself. The kernel stores no
 * rate and no window: see the metric block in struct task for why a shared
 * window record would let two consumers corrupt each other's baseline.
 *
 * NOT a coherent cross-counter snapshot: the counters are independent RELAXED
 * atomics, so a sample taken while the task runs can straddle an update. That
 * is the same contract the counters themselves carry, and it is sufficient for
 * rate derivation, where a one-event skew is absorbed by the next sample. */
typedef struct task_acct_sample {
    uint64_t timestamp_ns;          /* uptime_ns() at the moment of the read */
    uint64_t user_time_ns;
    uint64_t kernel_time_ns;
    uint64_t io_read_count;
    uint64_t io_read_bytes;
    uint64_t io_write_count;
    uint64_t io_write_bytes;
    uint64_t io_other_count;
    uint64_t io_other_bytes;
    uint64_t wakeup_count;
    uint64_t timer_create_count;
} task_acct_sample_t;

/* Task Control Block */
struct task {
    uint32_t    pid;            /* process ID */
    uint32_t    state;          /* TASK_RUNNING, TASK_READY, etc. */
    uint64_t    rsp;            /* saved stack pointer (interrupt frame) */
    uint8_t    *stack_base;     /* kernel stack: lowest usable byte of a kstack_alloc run */
    /* Superseded exec kernel stack awaiting reclamation.
     *
     * task_exec() cannot free the stack it replaces: its own caller
     * (exec_loader_func / the syscall path) is still executing on that stack
     * and keeps using it until the task iretqs to ring 3. The old base is
     * parked here instead and drained at the two points where the task is
     * provably no longer on it -- the START of the task's NEXT task_exec (it
     * had to re-enter the kernel on the NEW stack to get there) and
     * task_cleanup (the task is TASK_DEAD and off-CPU). Without this, every
     * re-exec leaked TASK_STACK_SIZE + one guard page permanently. At most one
     * stale stack per task is outstanding, and reap returns it. */
    uint8_t    *stack_pending_free;
    uint64_t    kernel_rsp;     /* top of kernel stack (for TSS rsp0) */
    uint8_t    *user_stack_base;/* base of user stack (NULL for kernel tasks) */
    const char *name;           /* human-readable name */
    uint32_t    parent_pid;     /* PID of parent (0 for init) */
    /* --- POSIX process group + session (job control) ---
     * pgid/sid are the process-group and session IDs. PID 0 is its own
     * session+group leader (pgid=sid=0); every other task inherits its creator's
     * pgid+sid at create/fork (a fresh new process joins the parent group until
     * it setpgid/setsid). Mutated only via pgroup_setpgid/pgroup_setsid under the
     * single job-control lock (kernel/ipc/pgroup.h); a lone getter read is a
     * plain aligned load (no tearing). has_execed is a monotonic flag set once
     * after a successful task_exec (atomic RELEASE); pgroup_setpgid ACQUIRE-loads
     * it and returns EACCES for an already-exec'd child, per POSIX. */
    uint32_t    pgid;           /* process-group ID */
    uint32_t    sid;            /* session ID */
    uint8_t     has_execed;     /* 1 after first successful exec (setpgid -> EACCES) */
    int32_t     exit_status;    /* exit code (set on TASK_DEAD) */
    int32_t     wait_pid;       /* PID we're waiting on (-1 = none) */
    /* --- Current working directory (process-wide, shared by all threads) ---
     * Canonical absolute path "X:\\...". Read/written only via task_get_cwd /
     * task_set_cwd, which snapshot/commit under cwd_lock so a concurrent
     * SetCurrentDirectory on one thread can never be observed half-written by
     * another (the whole struct is shared across threads[]). */
    char        cwd[TASK_CWD_MAX];
    spinlock_t  cwd_lock;
    /* Serializes a SetCurrentDirectory COMMIT (the hidden "=X:" drive-cwd env
     * update + the task cwd write) as one transaction so two threads changing to
     * the same drive concurrently cannot commit different winners to cwd vs "=X:"
     * (TODO-22 s12 adversarial finding). A SLEEPING mutex, not a spinlock: the env
     * update allocates. Lock order: chdir_lock (outer) -> environ_lock (inside
     * env_set) -> cwd_lock (inside task_set_cwd); the two inner locks are never
     * held simultaneously. Taken ONLY on the chdir path. */
    mutex_t     chdir_lock;
    /* --- Per-process environment + arguments (env.h API) ---
     * environ: NULL-terminated "KEY=VALUE" UTF-8 array; argv: NULL-terminated
     * argument array. Both are process-wide (shared by all threads[]) and are
     * mutated/read ONLY via the env.h API (env_get_copy/env_set/env_unset/
     * env_copy/env_free) or task_set_argv, which serialize on environ_lock.
     * environ_lock is a MUTEX, not a spinlock: env mutation allocates/frees
     * heap+PMM (forbidden under a spinlock) and env is thread-context-only
     * (never touched from an ISR). Freed at the task_cleanup reap barrier. */
    char      **environ;        /* "KEY=VALUE" strings, or NULL */
    uint32_t    environ_count;  /* live entries (excludes NULL terminator) */
    uint32_t    environ_bytes;  /* cached SUM(strlen(entry)+1) under environ_lock; O(1) block cap */
    char      **argv;           /* argument strings, or NULL until argv setup */
    int         argc;
    mutex_t     environ_lock;
    /* exec_pending state machine (bulletproofing):
     *   task_exec():  exec_pending = 1, exec_pending_tick = uptime()
     *   schedule():   exec_pending = 0 on switch-in (frame consumed)
     *   Stuck:        if exec_pending && (uptime() - exec_pending_tick) > 10 -> force-clear + WARN
     * A stuck exec_pending means the task was never scheduled in -- frame is lost. */
    uint32_t    exec_pending;       /* 1 = exec'd frame pending, skip save on switch-out */
    uint64_t    exec_pending_tick;  /* tick when exec_pending was set (0 = not pending) */
    /* --- Process accounting: times, I/O, context switches ---
     * Statistical tick accounting: the timer-tick ISR charges one tick quantum
     * to user_time_ns or kernel_time_ns by the interrupted ring (CS & 3). I/O
     * counters are bumped in the handle-based read/write path; ctxsw counters
     * in the two scheduler switch paths. All plain uint64_t written with
     * __atomic RELAXED -- independent monotonic counters, single-writer on the
     * single-CPU BSP today, RELAXED-in-spirit for the future SMP scheduler (no
     * multi-field snapshot coherence is required, so no acquire/release).
     * create_time_filetime is an absolute FILETIME captured ONCE at creation
     * (stable across a later KeSetSystemTime/NTP step); create_time_ns is the
     * monotonic creation stamp. Per-THREAD ctxsw/CPU-time + the /sys/sched view
     * are owned by the per-thread scheduler-stats surface (which aggregates, not
     * duplicates, these per-process totals); VM/fault counters are owned by the
     * VMM per-process memory-counter surface. */
    uint64_t    create_time_ns;      /* uptime_ns() at task_create() */
    uint64_t    create_time_filetime;/* absolute FILETIME at creation, or 0 if unsourced */
    uint64_t    user_time_ns;        /* ring-3 ticks charged (statistical) */
    uint64_t    kernel_time_ns;      /* ring-0 ticks charged (statistical) */
    uint64_t    io_read_count;       /* handle/legacy file read operations */
    uint64_t    io_read_bytes;       /* bytes read via handle/legacy file path */
    uint64_t    io_write_count;      /* handle file write operations */
    uint64_t    io_write_bytes;      /* bytes written via handle file path */
    uint64_t    vol_ctxsw;           /* voluntary switches (yield/block) */
    uint64_t    invol_ctxsw;         /* involuntary switches (preempt) */
    /* --- Control I/O, wakeup, and timer-creation metrics ---
     * Same RELAXED monotonic discipline as the counters above. Each metric has
     * exactly ONE canonical event at ONE instrumentation layer, because the
     * same logical action is reachable from several layers and counting it at
     * more than one inflates every rate derived from it:
     *   io_other_*         a COMPLETED device-control request, counted once at
     *                      completion with the bytes it actually transferred.
     *                      A failed or zero-byte control still counts as an OP
     *                      (it occupied the device) and contributes no bytes.
     *   wakeup_count       a thread of this task went BLOCKED -> READY because
     *                      a synchronization primitive released it. Waking an
     *                      already-runnable thread, a preemption requeue, and
     *                      thread creation are NOT wakeups: they reach READY
     *                      without a wait ever having been satisfied. Of the
     *                      17 sites assigning THREAD_READY only the 10 wait
     *                      grants go through task_wake_thread() (event x2,
     *                      semaphore, mutex, condvar x2, rwlock x2, ob_mutex,
     *                      and thread_exit's joiner release).
     *   timer_create_count a timer OBJECT was created. Arming and rearming an
     *                      existing timer are not creations.
     * No RATE is stored here. A sampler reads these through task_acct_sample()
     * under one coherent timestamp and each policy consumer keeps its own prior
     * sample; one shared window record in the kernel would let two consumers
     * reset each other's baseline and read mismatched samples. */
    uint64_t    io_other_count;      /* completed device-control operations */
    uint64_t    io_other_bytes;      /* bytes transferred by control operations */
    uint64_t    wakeup_count;        /* BLOCKED -> READY wait grants received */
    uint64_t    timer_create_count;  /* timer objects created by this process */
    /* Exception-dispatch telemetry rate gate (TODO-23 s16): packed
     * {window_ms:44, count:20}, updated by a lock-free CAS in
     * except_telem_rate_gate(). Caps per-process dispatch-telemetry events so a
     * process spraying intentional exceptions cannot flood the structured log.
     * Attribution is best-effort until per-CPU current-task lands (TODO-07). */
    uint64_t    except_telem_rate;
    uintptr_t   cr3;            /* per-process PML4 phys addr (0 = kernel PML4) */
    /* --- Per-task thread list --- */
    struct thread threads[THREAD_MAX];   /* thread pool for this task */
    uint32_t     num_threads;            /* number of threads (>= 1, thread 0 = main) */
    mutex_t      thread_lock;            /* held to make, reap, end or suspend one of them */
    /* --- Signal state --- */
    struct signal_state signals;         /* per-task signal handlers + pending mask */
    /* --- Object Manager handle table --- */
    HANDLE_TABLE handle_table; /* per-process handle table */
    uint64_t total_handles_created; /* cumulative handle allocs, diagnostics (64-bit: no wrap) */
    /* --- Security token --- */
    void *token;                         /* ACCESS_TOKEN * (NULL until SRM assigns one) */
    /* --- Per-process syscall filter (seccomp / SystemCallDisablePolicy) ---
     * NULL = no filter (all syscalls allowed). Published/read via __atomic
     * acquire/release; superseded snapshots are chained on retired_prev and
     * the whole chain is freed at task_cleanup (the reap barrier), NOT at the
     * TASK_DEAD transition -- consistent with how the kernel stacks/CR3 are
     * reclaimed. MUST be explicitly reset to NULL on task-slot (re)creation --
     * a stale pointer from a prior tenant would be a use-after-free AND a
     * sandbox escape. syscall_filter_counted tracks whether this task still
     * contributes to g_syscall_filter_count, so the count can drop at
     * TASK_DEAD (stops taxing the global fast path) while the memory free
     * waits for the reap barrier -- and neither step double-counts. */
    struct syscall_filter *syscall_filter;
    uint8_t syscall_filter_counted;
    /* --- Per-process mitigation policy (SetProcessMitigationPolicy /
     * prctl-style hardening) --- monotonic bitmask: bits are only ever set,
     * never cleared, for a process's lifetime. Set via __atomic_fetch_or
     * (ACQ_REL) and read via __atomic_load_n (ACQUIRE) through the
     * task_mitigation_* accessors; a plain |= would drop a concurrent set on
     * SMP. Zeroed on slot (re)creation like syscall_filter; inherited from the
     * parent at task_fork (a spawn via NtCreateProcess starts fresh). See
     * include/kernel/nt/mitigation_policy.h for the MIT_* bit definitions. */
    uint64_t mitigation_flags;
    /* --- SearchPathW current-directory ordering policy (SetSearchPathMode) ---
     * Holds the applied BASE_SEARCH_PATH_* bits that decide whether SearchPathW
     * consults the current directory before or after the system directories, and
     * whether the choice is permanent (locked). 0 = unset -> default SAFE ordering
     * (CWD searched after PATH). Updated ONLY via SetSearchPathMode's __atomic CAS
     * loop (a plain store would drop a concurrent set and could downgrade a
     * PERMANENT enable on SMP); read via an ACQUIRE load. Zeroed on slot
     * (re)creation and reset to the safe default at fork (an unsafe CWD-first
     * ordering must never be inherited). See include/kernel/env_searchpath.h. */
    uint32_t search_path_mode;
    /* --- OpenBSD-style process restriction (pledge / unveil) ---
     * pledge_mask holds ALLOWED syscall-category bits with a sentinel (bit 63)
     * marking "has pledged"; 0 = never pledged (all allowed). Tighten-only via a
     * CAS intersection (see pledge_apply) -- a plain |= would EXPAND privilege.
     * unveil_list is a leaf-lock-guarded, append-only allowlist of folded path
     * prefixes; NULL = full filesystem visible. Both are zeroed on slot
     * (re)creation and inherited fail-closed at fork BEFORE the child is
     * published. Freed at the reap barrier (pledge_unveil_teardown). See
     * include/kernel/nt/pledge.h. */
    uint64_t pledge_mask;
    struct unveil_entry *unveil_list;
    uint8_t  unveil_locked;
    uint8_t  unveil_active;      /* set on the first unveil_add OR unveil_lock: the
                                  * task is now filesystem-restricted, so an ACTIVE
                                  * but EMPTY list (lock-before-add) denies all --
                                  * enforcement gates on THIS, not unveil_list != NULL */
    uint32_t unveil_gen;         /* bumped under unveil_lock on every add/replace;
                                  * lets a lock-free clone detect concurrent mutation */
    spinlock_t unveil_lock;
    /* --- Job Object membership (Win32 Job Objects) ---
     * NULL = not in a job. When set, this task holds ONE Ob reference on the
     * JOB_OBJECT body (so the job outlives the member); the job's member_pids
     * array holds this task's pid. Set only under the job's own spinlock by
     * ob_job assign / fork-inherit; cleared (and the Ob ref dropped) by
     * ob_job_detach_task from EVERY process-death path. Zeroed on slot
     * (re)creation like the pledge fields. Typed struct pointer (not void*) so
     * the compiler enforces the lifetime contract. See kernel/ob/ob_job.h.
     *
     * job_lock serializes ALL reads/writes of `job` (assign, detach, fork
     * inherit) so the raw pointer is never freed out from under a concurrent
     * user. Lock order is job_lock -> the JOB_OBJECT's own spinlock (never the
     * reverse). A task holding its membership reference keeps the job alive
     * until its own detach drops it under job_lock, so no assignment can free
     * the job while a detacher is mid-flight. Zero-init (SPINLOCK_INIT) is an
     * unlocked lock. */
    struct job_object *job;
    spinlock_t job_lock;
    uint8_t  job_self_exit_pending; /* set by job_on_close so ObpFreeHandle drops ref first */
    int32_t  job_self_exit_code;    /* exit status for deferred job_on_close self-exit */
    event_t  exit_event;            /* manual-reset event signalled at TASK_DEAD transition */
    void    *ob_process_obj;        /* canonical PROCESS_OBJECT* for this task (ob_process.c) */
    uint8_t  nt_auto_reap;          /* 1 for NtCreateProcess children: defer off-CPU reap to sys_wq */
    uint8_t  cleaned_up;            /* atomic exactly-once guard for task_cleanup() */
    uint8_t  published;             /* 1 once slot construction finished and PID is visible */
    work_item_t reap_work;          /* caller-owned work item for off-CPU NT process reaping */
    /* What joining `job` folded from this task's usage into the job's quota
     * block (kernel/quota/quota.h). Published with the membership and consumed
     * by the detach, both under job_lock, so exactly one detacher withdraws it.
     *
     * It must be RECORDED rather than recomputed: only this amount is owned by
     * the membership. Post-join charges reached the job through chain receipts
     * and are returned by those receipts, so withdrawing the task's current
     * usage at detach would return them twice and corrupt other members'
     * accounting. Zeroed on slot (re)creation like the job pointer. */
    struct quota_absorb_record job_absorb;
    /* Cumulative accounting values captured when this task JOINED `job`, so the
     * job's CPU/I/O aggregate covers what its members did WHILE ASSOCIATED.
     *
     * Without a baseline the aggregate is the sum of member LIFETIME totals, so
     * a process that burned an hour of CPU and was then assigned to a job would
     * hand that hour to the job retroactively -- and a job used to measure a
     * workload would report time nobody spent in it. Subtracting the baseline
     * makes both halves of the lifetime consistent: a live member contributes
     * (current - base) at query time and a departing one folds exactly the same
     * delta into the persistent accumulators.
     *
     * Published under job->lock in the SAME critical section that appends the
     * pid to member_pids[], so a collector walking that array under the same
     * lock can never observe a member whose baseline is not yet set. Consumed
     * by the detach that claims the membership.
     *
     * Deliberately NOT reset on slot (re)creation, unlike `job` and
     * `job_absorb`: it is meaningless without a membership and is overwritten
     * by every path that creates one (ob_job_assign, and fork inheritance,
     * which routes through it). A reused slot's stale value is therefore never
     * read -- and zeroing it would suggest the field means something when no
     * membership exists, which is exactly what it must not be read as. */
    struct task_acct_base job_acct_base;
    /* --- Resource quota accounting (kernel/quota/quota.h) ---
     * `quota` is this process's own accounting block; `quota_user` is the
     * canonical block shared by every process running as the same owner SID,
     * so a per-user budget cannot be multiplied by opening more processes.
     * The task holds ONE reference on each.
     *
     * quota_lock guards BOTH pointers, and guarding them is not a formality: a
     * charger must load a pointer AND acquire its reference inside this lock,
     * because teardown clears and dereferences under the same lock. A bare
     * release-store would order the publication but would not stop a reader
     * that already loaded the pointer from referencing a block the final
     * dereference has since freed. The pair is written and cleared together,
     * so both are read in one critical section. Zero-init (SPINLOCK_INIT) is
     * an unlocked lock; NULL blocks are normal before quota_task_init and
     * after quota_task_teardown. */
    struct quota_block *quota;
    struct quota_block *quota_user;
    spinlock_t quota_lock;
    /* Charge gate: {state, in-flight charger count} packed in one word, read and
     * written ONLY through the quota_gate_* helpers in kernel/quota/quota_ledger.h
     * (see the state machine documented there). Every chain charge enters it, so
     * a job-membership transition can drain chargers and publish membership
     * atomically with respect to charging. Zero-init decodes as OPEN with nothing
     * in flight, which is exactly what a fresh slot must mean; task death
     * publishes SEALED and a reused slot is re-zeroed like every other field.
     *
     * It is deliberately NOT inside the ledger below: a gate reachable only
     * through a ledger would be bypassed by every charger that keeps its receipt
     * in its own structure, and it would force the charge path to allocate. */
    atomic64_t quota_gate;
    /* Outstanding-obligation ledger, or NULL until something charges through it.
     * Guarded by quota_lock like the block pair above, with ONE deliberate
     * difference: it is cleared at REAP (quota_ledger_task_release), not at death,
     * because obligations for resources that outlive the task must stay
     * returnable after quota_task_teardown has released the blocks. The ledger is
     * refcounted, so an obligation outliving even the reap keeps its own storage
     * alive. */
    struct quota_ledger *quota_ledger;
    /* --- User-mode ABI --- */
    uint64_t kernel_gs_base;             /* MSR 0xC0000102 value; 0 for kernel tasks */
    void *peb;                           /* PEB * in user address space (NULL for kernel tasks) */
    void *teb;                           /* TEB * in user address space (NULL for kernel tasks) */
    uint64_t tls_bitmap;                 /* per-process TLS bitmap: bit N = slot N allocated */
    uint64_t tls_expansion_bitmap[16];   /* 1024 expansion slots (indices 64-1087) */
    uint8_t  tls_expansion_allocated;    /* 1 if expansion array has been demand-allocated */
    /* --- ELF auxv --- */
    void    *user_auxv;                  /* user-space VA of first AT_TYPE qword (0 if none) */
    uint32_t user_auxv_pairs;            /* number of (type, value) pairs including AT_NULL */
    uint32_t _auxv_pad;
    /* --- Loaded binary format name (set by task_exec) ---
     * Points at a static string from the exec format registry (e.g.
     * "ELF", "PE32+", "EIF"). Read by the user-mode launcher
     * (test_usermode.c) to surface which loader picked the binary
     * in the `UTEST: <name>: format=<fmt>` per-binary log line,
     * so a regression that silently routes PE binaries through the
     * ELF loader surfaces even when the binary itself exits 0.
     * NULL until the first successful task_exec on this task. */
    const char *loaded_format;
    /* --- Ring-3 test harness self-report (SYS_TEST_REPORT) ---
     * What the binary says it did: assertions passed/failed and how many
     * skip BLOCKS it took (one UTEST_SKIP guards a block that may contain
     * several assertions, so this is never an assertion count). Claimed
     * with an atomic compare-exchange and published with a second one, so
     * exactly one submission per image wins even with several user
     * threads; read by the user-mode launcher (test_usermode.c) with a
     * paired acquire, after the task is dead and before task_cleanup.
     *
     * Every value is ring-3 supplied and therefore untrusted: `state`
     * carries the fail-closed verdict (see TASK_UTEST_REPORT_*) and the
     * launcher escalates INVALID to a FAIL rather than trusting counts.
     *
     * KERNEL_TESTS-only, member AND type: a release kernel has no
     * launcher to read it, and carrying it there cost 16 bytes on every
     * one of the TASK_MAX slots plus a shift in slot-to-cache-line phase. */
#ifdef KERNEL_TESTS
    struct task_utest_report utest_report;
    /* Source-level per-binary stdout capture ownership. Set once at
     * spawn (task_create_captured), inherited unchanged across fork() --
     * the OPPOSITE of utest_report above, which is per-process and reset
     * on every constructor. utest_capture_seq is meaningful ONLY in the
     * OWNER's own slot (tasks[utest_capture_owner_pid]): every task in a
     * fork tree sharing one owner draws from THAT slot's counter rather
     * than its own, giving an O(1) unique sequence number across the
     * whole tree with no parentage walk.
     *
     * The draw is made under s_capture_budget_lock (test_usermode.c), not
     * by a bare atomic_fetch_add as it was before the producer emission
     * budget shipped: the sequence number, the budget verdict and the
     * run-wide charge have to be ONE decision, or a descendant can draw a
     * number after another CPU has already published the stream's
     * terminator. It stays an atomic_t because readers outside that lock
     * (tests, diagnostics) still load it without taking it.
     *
     * IT IS NOT A PHYSICAL-ORDER GUARANTEE. The values are unique and
     * monotonically ASSIGNED, but two tasks sharing one owner (a fork
     * descendant, or a second thread) can reach this counter
     * concurrently, and klog releases its ring lock before the serial
     * write, so the order records land on the wire can differ from
     * their seq order. Every consumer MUST reassemble by sorting on
     * seq, never by position in the stream; the host reconciler
     * (scripts/utest-capture.py) does exactly that. An earlier version
     * of this comment claimed emission order was preserved as well,
     * which would invite a future consumer to undo that rule.
     *
     * The per-write escape/chunk staging buffer deliberately does NOT
     * live here: it is a local (stack) variable inside the syscall's own
     * write loop (struct utest_capture_ctx, test_usermode.h), scoped to
     * ONE call on ONE thread's own stack. Chunking was only ever meant
     * to span one write() call (each call gets its own final=1
     * terminator, never coalesced with a later call), so nothing needs
     * to persist here between calls -- and a stack-local buffer needs no
     * lock at all, closing both the intra-task multi-writer buffer race
     * and the cross-thread chunk-ordering race an earlier per-task
     * buffer design had.
     *
     * Reading task_current() to decide "is THIS task captured" carries a
     * pre-existing, project-wide limitation this feature does not close:
     * task_current()/thread_current() resolve through a GLOBAL scheduler
     * cursor, not per-CPU state (documented at ssdt.c:36-41 for the
     * identical previous_mode lookup). On real multi-CPU AP scheduling,
     * CPU A's task_current() call could race CPU B's context switch and
     * return CPU B's struct task *, misattributing bytes to the wrong
     * owner. Every other task_current()-dependent kernel behavior has
     * this same exposure; closing it needs the per-CPU current-task
     * cursor work tracked in the SMP Phase 2 per-CPU run queues TODO
     * (03-memory-concurrency/TODO-07) -- out of scope here for the same
     * reason ssdt.c accepted it rather than fixing it inline. */
    uint8_t  utest_capture_active;
    uint32_t utest_capture_owner_pid;
    atomic_t utest_capture_seq;
    /* Producer-side emission-budget latch. Like utest_capture_seq it is
     * meaningful ONLY in the OWNER's slot, and like it, a fork descendant
     * charges the OWNER's latch rather than its own. Once set, this owner
     * has emitted its one [UTEST-CAPTURE-OVER] marker and every later
     * chunk is dropped, so an abusive binary's wire cost stops growing.
     *
     * The COMPOUND decision is what s_capture_budget_lock (test_usermode.c)
     * protects: latch, sequence draw and run-wide charge are linearized
     * together, so the overflow marker is always the owner's highest
     * emitted sequence number. Making the field atomic alone would leave
     * each access individually safe and the DECISION racy -- which is the
     * failure the lock exists to close, and why the lock is not optional.
     *
     * EVERY access is nonetheless atomic, because the lock does not
     * synchronize the one reader that runs outside it: the emitter's fast
     * path loads this in test_usermode_capture_start to enter discard mode
     * without paying an acquisition on every well-behaved write. That read
     * is deliberately lock-free -- the value is monotonic within a run, so
     * a stale 0 only costs one more trip through the locked claim -- but
     * monotonicity is an argument about VALUES and cannot license a data
     * race, so the load pairs with a release store rather than reading a
     * plain byte another CPU may be writing. The remaining access,
     * task_utest_capture_reset, runs before the slot is published. */
    uint8_t  utest_capture_stopped;
    /* The launcher's end-of-binary REAP FENCE, kept separate from the budget
     * latch above even though both suppress payload.
     *
     * They mean different things and the wire has to say which happened. A
     * budget stop is this owner spending its emission allowance, and every
     * write it truncates is owed an authenticated CUT so the host can tell a
     * policy stop from a corrupted stream. The reap fence is the launcher
     * tearing down a descendant that outlived its binary, where truncation is
     * intended and needs no per-write explanation.
     *
     * With one field they were indistinguishable: u_capture_emit_chunk
     * returns the same 0 for both, callers collapse both into ctx._discard,
     * and a write silenced by the reap fence would have been handed a CUT
     * claiming its payload stopped for a budget it never reached.
     *
     * PRECEDENCE, because both latches set is the NORMAL end state of a
     * budgeted binary rather than an error: the fence wins for PAYLOAD, since
     * suppressing payload past the fence is the fence's entire purpose. It
     * does not win for terminal metadata -- see u_capture_claim_terminal. */
    uint8_t  utest_capture_fenced;
    /* Monotonic stop epoch, 0 while this owner has never been stopped, and
     * set under s_capture_budget_lock in the same critical section that
     * latches utest_capture_stopped.
     *
     * The budget latch stops the WHOLE owner, so naming only the write whose
     * claim happened to trip it settles one write and silently strands every
     * peer open at that instant -- the masking `wr` was added to catch. Each
     * armed write instead snapshots this epoch, and any write whose snapshot
     * is OLDER than a later non-zero epoch knows it was cut by that stop,
     * whether it learns this at its own capture_end or only at teardown. That
     * makes settlement a property each write evaluates for itself rather than
     * something the tripping thread must do for threads it cannot see. */
    uint32_t utest_capture_stop_epoch;
    /* The run-boundary reap's PUBLICATION latch, meaningful ONLY in the
     * OWNER's slot, and the one capture field that is not about the wire.
     *
     * Every other latch above suppresses OUTPUT. This one suppresses
     * EXISTENCE: while it is set, task_fork refuses to publish a new child
     * that would inherit this owner's capture channel, so the reap's tree
     * stops growing under it. Without that refusal the reap can only take a
     * census -- it observes the task table while task_fork publishes into it
     * with num_tasks++ under a protocol the reap does not participate in, so
     * a descendant published just after the terminal walk passed its slot is
     * missed entirely and the survivor count is best-effort by construction.
     *
     * Written ONLY under pgroup_jobctl_lock, which is the lock all three
     * publication sites (task_create_internal, task_create_process,
     * task_fork) already take around num_tasks++. That is the whole
     * interlock: the admission check and the publication are ordered by the
     * same lock, so a fork either sees the latch and is refused, or is
     * already published where every later walk finds it. A different lock --
     * including s_capture_budget_lock, which orders the wire latches above --
     * would leave exactly the Dekker window the latch exists to close.
     *
     * MONOTONIC FOR THE SLOT'S LIFE, and deliberately so: there is no
     * unlatch. The reap runs once per binary, at the end of that binary, and
     * an owner whose tree has been reaped must never accept a new descendant
     * again -- clearing the latch would reopen the race for anything that
     * forked after the final census. It is zeroed only by
     * task_utest_capture_reset, i.e. by the constructor of whatever task next
     * occupies the slot. */
    uint8_t  utest_capture_reaping;
    /* How many of this task's threads are INSIDE task_fork right now,
     * constructing a capture-inheriting child.
     *
     * Incremented at admission (before any allocation) and decremented only
     * after the child's constructor has fully finished -- past num_tasks++,
     * past ob_process_create/ob_thread_create -- both under
     * pgroup_jobctl_lock. The reap drains this to zero across every live task
     * before it kills anything, which is what makes the census a statement
     * rather than a snapshot: after the drain no capture-inheriting fork is
     * in flight and the latch above refuses every new one, so the tree is
     * frozen.
     *
     * A COUNT, not a flag, and per TASK rather than global. Both halves were
     * wrong in the first shape, and each failed in a different direction:
     *
     *   - A GLOBAL counter accumulates across tasks, so a forker terminated
     *     between its increment and its decrement strands the total for the
     *     rest of the boot and every later reap drains to a timeout. Per-task
     *     state is DERIVABLE instead -- the reap scans slots, so a dead
     *     forker's registration stops being waited on (see the stranded
     *     accounting in task_utest_capture_fork_pending_count).
     *   - A per-task FLAG is lossy the other way. task_fork keys its
     *     registration on current_task, and a task owns threads[THREAD_MAX];
     *     two of its threads forking concurrently on separate CPUs would both
     *     set one byte, and the FIRST to finish would clear it while the
     *     second constructor was still running -- the drain then reads zero
     *     and declares frozen a tree that is not. Single-global-current_task
     *     dispatch makes that unreachable today, which is precisely why it is
     *     fixed here rather than relied upon: nothing gates SYS_FORK to the
     *     main thread, so the shape has to be right before the scheduler is.
     *
     * The decrement is placed after the Object Manager registrations, not at
     * num_tasks++, because publication is not the end of the constructor:
     * task_fork keeps writing tasks[child_pid] afterwards, and a reap that
     * considered the fork finished at publication could terminate and
     * task_cleanup that child while its constructor was still running. */
    uint32_t utest_capture_fork_inflight;
    /* WHICH capture owner the in-flight constructors above belong to.
     *
     * A second copy of information utest_capture_owner_pid already holds, and
     * it exists because that field does not survive long enough. A forker
     * that dies mid-constructor leaves its registration behind; the reap then
     * task_cleanup()s it, and task_utest_capture_unlink clears
     * utest_capture_active and utest_capture_owner_pid -- deliberately, so
     * the slot stops being SELECTED -- while the count itself remains, since
     * nothing may clear a registration whose constructor could still be
     * running. The slot is left holding an ownerless registration.
     *
     * That is not merely untidy. Task slots are not reused within a boot, so
     * task_utest_capture_reset never runs on that slot again and the
     * registration is permanent; and if the census counted every nonzero slot
     * it would attribute one binary's stranded fork to EVERY later binary,
     * each of which would then emit [UTEST-CAPTURE-REAP-DEGRADED] and be
     * refused by the host despite having a perfectly exact census. One
     * mid-fork death would invalidate the rest of the suite until reboot.
     *
     * So the owner is recorded separately, at admission, and unlink does not
     * touch it: the census scopes to its own owner and a stranded
     * registration degrades exactly the one run it belongs to. */
    uint32_t utest_capture_fork_owner;
    /* Per-invocation loader evidence for THIS task. Reset by every
     * CONSTRUCTOR, so a fork descendant never presents its parent's
     * verdict -- but deliberately NOT by task_exec, which is where
     * utest_report above is reset and where this record must survive:
     * the loader sets reached_exec and then calls task_exec on itself,
     * so resetting there would erase the evidence at the exact moment it
     * becomes load-bearing. Same lifetime as the capture fields, for the
     * same self-transition reason. */
    struct task_utest_loader utest_loader;
#endif
    /* --- User-mode section-view VA bump allocator ---
     * Per-task bump pointer for MapViewOfSection / sys_shmem_map. The
     * task's private user address space has a dedicated range starting
     * at SECTION_VIEW_BASE (0x10000000) that is NOT in the USER_ELF
     * region -- mapping a shmem frame there installs User-bit PTEs
     * independent of the image range. Each view bumps the pointer by
     * its page-rounded size; no reclaim on unmap (simple, no
     * fragmentation, bounded by SECTION_VIEW_LIMIT). Resets on
     * task_exec (fresh process image starts fresh). */
    uintptr_t next_section_view_va;      /* 0 = no view yet, >0 = next free VA */
    /* --- Per-process resource limits (POSIX rlimit model) ---
     * Process-wide, shared by every thread in threads[]. Read/written ONLY via
     * task_rlimit_get / task_rlimit_set, which snapshot/commit under rlimit_lock
     * (irqsave, because a future RLIMIT_CPU enforcer runs in the timer-tick ISR
     * that already touches this struct). rlimit_lock is a leaf lock: never held
     * across another lock or any blocking op. Indexed by the RLIMIT_* ABI values
     * in kernel/task_limits.h; PID 0 gets defaults, every other task inherits its
     * creator's array at create/fork and preserves it across exec. */
    rlimit_t    rlimits[RLIM_NLIMITS];
    spinlock_t  rlimit_lock;
    /* --- Windows quota policy (kernel/quota/quota_policy.h) ---
     * The ProcessQuotaLimits fields that have no other home: working-set
     * bounds, pagefile limit, flags, CPU rate word. Pool limits live on the
     * quota block and TimeLimit lives in rlimits[RLIMIT_CPU]; this record is
     * only the remainder, so no limit is stored in two places.
     *
     * quota_policy_lock is a SPINLOCK: it serializes the whole
     * ProcessQuotaLimits query/commit transaction, and nothing under it can
     * block -- rlimit_lock and the quota block's lock are themselves irqsave
     * spinlocks over a bounded number of atomic stores. A mutex would have
     * been the natural fit for a "long" transaction, but mutex_unlock clears
     * `locked` before the owner fields (src/kernel/sched/mutex.c), so a
     * contended SMP handoff can strand the new owner -- a security-relevant
     * transaction must not depend on that. LOCK ORDER: quota_policy_lock ->
     * {quota_lock, rlimit_lock, quota block lock}; never the reverse.
     * Initialized once per slot; the VALUES are reset by quota_policy_reset()
     * when a slot is reused, so a recycled PID never inherits the dead
     * process's limits. */
    quota_policy_t quota_policy;
    spinlock_t     quota_policy_lock;
#ifdef KERNEL_TESTS
    /* Site-targeted fault-injection arm (FAULT_KMALLOC_SITE / FAULT_PMM_SITE).
     *
     * Packed as FI_ARM_PACK(allocator_tag, FAULT_SITE_*); 0 = disarmed. The
     * COMPLETE arm program lives in this one word on the TASK, never split
     * with per_cpu_data: the ordinal countdowns are per-CPU and therefore
     * carry the documented "a migrating task does not trigger" caveat
     * (include/kernel/smp.h), which a named-site selector must not inherit
     * -- a site test that silently stops firing after a migration would
     * certify a branch it never exercised.
     *
     * Single shot: the allocator gate consumes it with a compare-exchange,
     * so exactly one allocation can fire even when sibling threads on other
     * CPUs reach the same site simultaneously. Reset on slot reuse.
     *
     * INDEXED BY ALLOCATOR (FI_ARM_SLOT) because the ordinal countdowns it
     * sits beside are themselves per-allocator: one shared word would make
     * arming a kmalloc program silently delete a live pmm one. */
    uint32_t    fault_site_arm[FI_ALLOC_COUNT];
#endif
};

/* Task entry function type */
typedef void (*task_entry_t)(void);

#ifdef KERNEL_TESTS
/* Reset the capture fields to "not captured" -- called by EVERY task
 * constructor exactly like TASK_UTEST_REPORT_RESET, so a fresh or recycled
 * slot never inherits a prior tenant's owner pid or a stale
 * partially-filled staging buffer. task_create_captured() (task.c) is the
 * only caller that arms capture afterward, and it does so BEFORE the new
 * task is published (num_tasks++), so a task cannot be selected by the
 * scheduler on another CPU and run with capture_active still unset. */
static inline void task_utest_capture_reset(struct task *t)
{
    t->utest_capture_active = 0;
    t->utest_capture_owner_pid = 0;
    atomic_set(&t->utest_capture_seq, 0);
    /* Cleared for the same reason the sequence counter is: a recycled slot
     * whose prior tenant had exhausted its budget would otherwise start
     * already latched and emit nothing at all, which reaches the host as a
     * binary that never wrote -- a silent false green, not a bounded stop.
     *
     * Atomic like every other access to this field. This one runs before
     * the slot is published, so nothing can observe it concurrently today;
     * it is written this way because slot reuse is planned, and 1 -> 0 is
     * the ONE transition that could let the lock-free fast path observe a
     * stale latch and silently discard a new tenant's output. */
    __atomic_store_n(&t->utest_capture_stopped, 0, __ATOMIC_RELEASE);
    /* The reap fence and the stop epoch clear here for exactly the reason
     * above, and ONLY here. A recycled slot inheriting a prior tenant's fence
     * would emit nothing and read as a binary that never wrote; one
     * inheriting a non-zero stop epoch would make every write it arms look
     * older than a stop that belongs to a different tenant, so each would
     * settle as budget-cut and the host would be told a policy stop happened
     * in a run that never had one. Both are false-green shapes, which is why
     * the constructor is the one place they are zeroed -- the UNLINK path
     * deliberately leaves the capture latches alone (see below). */
    __atomic_store_n(&t->utest_capture_fenced, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->utest_capture_stop_epoch, 0u, __ATOMIC_RELEASE);
    /* The publication latch and the in-flight-fork flag clear HERE and
     * nowhere else, for a stronger reason than the wire latches above.
     *
     * They are the only capture fields whose stale value fails CLOSED in a
     * way that is invisible: a recycled slot inheriting utest_capture_reaping
     * would have every fork by its descendants silently refused for the rest
     * of the boot, and one inheriting utest_capture_fork_inflight would make
     * the next reap's drain count a fork that is not running -- draining to a
     * timeout and downgrading an otherwise exact census. Neither shows up on
     * the wire, so neither would be caught by the framing assertions the
     * other latches are covered by; the constructor is the one place the
     * slot's history ends.
     *
     * Not atomic, unlike the latches above, because neither field is read
     * outside pgroup_jobctl_lock -- the constructor runs before publication,
     * so there is no concurrent reader to order against, and adding an
     * atomic here would suggest a lock-free reader that must never exist. */
    t->utest_capture_reaping = 0;
    t->utest_capture_fork_inflight = 0;
    t->utest_capture_fork_owner = 0;
}
#define TASK_UTEST_CAPTURE_RESET(tp) task_utest_capture_reset(tp)

#ifdef KERNEL_TESTS
/* Return a thread slot's capture evidence to "no write in flight"
 *. Called at slot construction AND after a slot's
 * evidence has been emitted at reap, so a reused slot never presents a prior
 * tenant's open write. That is a reachable shape, not a theoretical one: a
 * thread can die with a write open, be joined, and have its slot handed to a
 * new thread before the owner tree is reaped. Emission always runs BEFORE the
 * slot is published THREAD_FREE, so no window exists in which the evidence is
 * both still owed and already reachable by a new tenant. */
static inline void thread_utest_cap_reset(struct thread *thr)
{
    thr->utest_cap_state = (uint8_t)UTEST_CAP_THREAD_IDLE;
    thr->utest_cap_has_wid = 0;
    thr->utest_cap_death = (uint8_t)UTEST_CAP_DEATH_NONE;
    thr->utest_cap_wid = 0;
    thr->utest_cap_gen = 0;
    thr->utest_cap_stop_epoch = 0;
    thr->utest_cap_death_epoch = 0;
}

/* Snapshot HOW a thread holding an OPEN capture write stopped existing, at
 * the death transition itself.
 *
 * This must run at the real transition and not at reap. The launcher latches
 * the owner's reap fence BEFORE it starts killing, so a teardown that read
 * the fence later would see it set even for a thread killed long beforehand,
 * label that write `fenced`, and hand it the owner-wide exemption this
 * section exists to remove. Reading the fence HERE is the only point at which
 * the answer is still true.
 *
 * No logging and no allocation: this runs on the death path, which reaches it
 * at the elevated IRQL a syscall entry raised (task_death_teardown is
 * deliberately log-free for the same reason). The record itself is emitted
 * later, at the reap barrier, where logging is safe. */
void task_utest_cap_note_thread_death(struct task *t, struct thread *thr);

/* Snapshot every OPEN thread of a task at a task-wide death transition. */
void task_utest_cap_note_task_death(struct task *t);

/* The admission DECISION, as a pure function of the four state values it
 * actually depends on -- no task array, no lock, no globals.
 *
 * Split out for the reason the capture machinery splits out every other
 * decision it makes (u_capture_decide, u_capture_settle, the arming
 * postcondition): the live function operates on tasks[] under
 * pgroup_jobctl_lock, so its branches are only reachable from a real fork by
 * a real captured task on a real reaping tree -- which means the branches
 * that MATTER, the fail-closed ones, are exactly the ones a healthy run never
 * executes. A test that cannot reach them proves nothing about them, and the
 * kernel test surface may not touch live scheduler state to try.
 *
 * Returns 1 to admit (and, when `out_register` is non-NULL, whether this
 * admission takes a registration), 0 to refuse.
 */
static inline int task_utest_fork_admit_decide(int parent_captured,
                                               uint32_t owner_pid,
                                               int owner_reaping,
                                               uint32_t inflight,
                                               int *out_register)
{
    if (out_register)
        *out_register = 0;

    /* Not part of any capture tree: admit, register nothing. This is every
     * fork in a release-shaped workload. */
    if (!parent_captured)
        return 1;

    /* An owner that cannot exist. FAIL CLOSED -- admitting would publish a
     * child carrying the same unresolvable ownership, which no valid owner's
     * latch could refuse and no valid owner's census could see. */
    if (owner_pid >= TASK_MAX)
        return 0;

    /* The tree is being reaped: refuse, so it stops growing under the walk. */
    if (owner_reaping)
        return 0;

    /* Saturation. Refusing is the only safe direction: wrapping to zero would
     * report a tree frozen while a constructor is running, which is the one
     * outcome the whole interlock exists to prevent. */
    if (inflight == 0xFFFFFFFFu)
        return 0;

    if (out_register)
        *out_register = 1;
    return 1;
}

/* --- Run-boundary reap interlock (see utest_capture_reaping above) ---
 *
 * The reap lives in the test framework (test_usermode.c) but the state it has
 * to interlock with is the scheduler's publication protocol, so these two
 * calls are the seam: the launcher says WHEN, task.c owns the lock and the
 * fields. Neither is callable from a release build.
 *
 * Latch a capture tree against further publication. Idempotent, monotonic,
 * and taken under the publication lock, so on return every task_fork that
 * has not already published a descendant of `owner_pid` is guaranteed to be
 * refused. Does NOT wait -- forks already in flight are drained separately,
 * because the two are different questions and only the caller knows how long
 * it is willing to wait for the second. */
void task_utest_capture_reap_latch(uint32_t owner_pid);

/* How many capture-inheriting fork constructors are outstanding, split by
 * whether they can still be waited on. Derived by scanning published slots
 * under the publication lock rather than accumulated in a global, so no
 * arithmetic survives a task's death to be stranded.
 *
 * Returns the LIVE count -- constructors on tasks that are still running, and
 * therefore still going to finish. This is what the reap's drain waits for.
 *
 * `*stranded` (optional) receives the count on DEAD tasks. These cannot be
 * waited on: their thread will never reach the decrement, so waiting would
 * burn the whole bound and change nothing. They are reported rather than
 * ignored because the distinction they destroy is the point of the interlock
 * -- a registration on a task killed mid-constructor means a child may yet be
 * published, so the tree is NOT frozen and the census is not exact, even
 * though the drain has nothing left to wait on. Because the count is scoped
 * by utest_capture_fork_owner, that degrades the ONE run it belongs to and no
 * other. */
uint32_t task_utest_capture_fork_pending_count(uint32_t owner_pid,
                                               uint32_t *stranded);

/* Test shim over the pure admission decision above. */
int test_usermode_fork_admit_decide(int parent_captured, uint32_t owner_pid,
                                    int owner_reaping, uint32_t inflight,
                                    int *out_register);
#endif

/* Inherit capture ownership from parent to child unchanged -- the OPPOSITE
 * of task_utest_capture_reset above (which the child's slot already got
 * from its own constructor): a fork()'d descendant's writes belong to the
 * same test binary as its parent, not to a new owner of its own.
 * utest_capture_seq is deliberately left alone (task_utest_capture_reset
 * already zeroed it): only the OWNER's own slot is ever read, so a
 * descendant's own copy is never consulted. Extracted as its own function
 * (rather than left inline in task_fork) so it is unit-testable on two
 * plain struct task fixtures without a live scheduler. */
static inline void task_utest_capture_inherit(struct task *child,
                                              const struct task *parent)
{
    child->utest_capture_active = parent->utest_capture_active;
    child->utest_capture_owner_pid = parent->utest_capture_owner_pid;
}
#define TASK_UTEST_CAPTURE_INHERIT(childp, parentp) \
    task_utest_capture_inherit(childp, parentp)

/* UNLINK a reaped slot from its capture tree -- clear what SELECTS it, and
 * nothing else. Called from task_cleanup, at the reap barrier.
 *
 * The two fields cleared here are the ones every tree walk matches on, so a
 * slot that has been cleaned up stops being found. That is the whole job: a
 * child already reaped by its ring-3 parent otherwise still advertised
 * itself as a live member of its binary's tree, and the launcher's
 * run-boundary reap selected it and cleaned it a second time.
 *
 * WHAT IT MUST NOT TOUCH is the more important half, and using
 * task_utest_capture_reset here instead would be a silent regression rather
 * than a tidier call. That function also clears `utest_capture_stopped` and
 * `utest_capture_seq` -- and the launcher cleans up the OWNER at the end of
 * every binary. A descendant that outlived the reap still carries
 * owner_pid = that owner, and its next claim resolves the owner's slot to
 * read the stop latch the reap set. Clearing the latch would un-fence it,
 * and zeroing the sequence would restart its numbering at 0, so the run it
 * lands in receives authenticated records with duplicate sequence numbers --
 * which is precisely the failure the fence exists to prevent, reintroduced
 * by its own cleanup. The latch and the counter therefore outlive the slot's
 * membership deliberately; nothing reuses a pid within a boot, so nothing
 * can inherit them. */
static inline void task_utest_capture_unlink(struct task *t)
{
    t->utest_capture_active = 0;
    t->utest_capture_owner_pid = 0;
}
#define TASK_UTEST_CAPTURE_UNLINK(tp) task_utest_capture_unlink(tp)

/* Reset the loader evidence to "nothing observed" -- called by EVERY task
 * constructor, exactly like TASK_UTEST_REPORT_RESET, so a fresh or recycled
 * slot never presents a prior tenant's verdict. The all-zero state is the
 * meaningful one: no input armed, no stage reached, no frame adopted, no
 * ring-3 entry witnessed, which is what an uninitialized slot must read as
 * for the launcher to classify it as never-ran rather than believe it. */
static inline void task_utest_loader_reset(struct task_utest_loader *l)
{
    l->test_path         = (const char *)0;
    l->expect_digest     = (const uint8_t *)0;
    l->stage_fault       = 0;
    l->reached_exec      = 0;
    l->identity_mismatch = 0;
    l->frame_adopted     = 0;
    l->entered_user      = 0;
}
#define TASK_UTEST_LOADER_RESET(tp) task_utest_loader_reset(&(tp)->utest_loader)

/* Record that the scheduler ADOPTED this task's published exec frame.
 *
 * Called from the exec-frame adoption points, which are the only places
 * exec_pending transitions 1 -> 0 with a frame actually being consumed.
 * Deliberately NOT called "entered user": see the struct comment -- the
 * iretq and everything before it still have to succeed. This is the
 * evidence that separates "a frame was published but never adopted"
 * (provably never ran) from "adopted, then stopped reporting", which is
 * the ambiguity a bare timeout could not resolve.
 *
 * Why a dedicated flag rather than reading exec_pending. NOT because
 * exec_pending is swept on a timeout -- it is not, and an earlier version
 * of this comment claimed it was. EXEC_PENDING_STUCK_TICKS only gates a
 * WARN; every store of 0 is a constructor, a switch-in, or the
 * syscall-return path. The real reason is that a ZERO is ambiguous: it
 * means "adopted" AND "no frame was ever published", which are opposite
 * verdicts. frame_adopted only ever rises where a publication was
 * consumed, so it answers the question exec_pending conflates -- and it
 * does so without the launcher reading a live scheduler field whose
 * clearing rules belong to the scheduler.
 *
 * Precisely: it records that a switch-in or the syscall-return path
 * CONSUMED this task's publication, which for a single-threaded task --
 * the only shape the launcher spawns -- is the same event as running the
 * exec frame. A multi-threaded exec can separate the two, and the
 * scheduler's clear-versus-consume semantics there are an open design
 * question, owned by the per-CPU run-queue work in
 * 03-memory-concurrency/TODO-07. Where they diverge
 * this flag over-reports rather than under-reports, sending the ambiguous
 * case to FAIL instead of hiding a binary that ran. */
#define TASK_UTEST_LOADER_MARK_ADOPTED(tp) \
    __atomic_store_n(&(tp)->utest_loader.frame_adopted, 1u, __ATOMIC_RELEASE)

/* Record PROVEN ring-3 execution: a syscall arrived from CPL 3, so this
 * task demonstrably executed user-mode instructions. Set on every ring-3
 * syscall entry (INT 0x80, INT 0x2E, SYSCALL fast path) rather than at the
 * first one only -- the store is unconditional and idempotent, which costs
 * one release store per syscall in the KERNEL_TESTS flavor and avoids a
 * load-then-branch on the hot path. The release flavor compiles it out. */
#define TASK_UTEST_LOADER_MARK_ENTERED_USER(tp) \
    __atomic_store_n(&(tp)->utest_loader.entered_user, 1u, __ATOMIC_RELEASE)

/* Does this saved CS say the caller was executing at ring 3?
 *
 * Split out as a pure predicate so the rule deciding whether ring-3
 * evidence is recorded can be asserted on plain values -- no task, no
 * syscall, no scheduler. It is verdict-changing in BOTH directions: a
 * false negative reports a binary hanging in ring 3 before its first
 * syscall as never-ran, and a false positive hides a never-adopted frame
 * as an ordinary failure. A rule that dangerous should not be reachable
 * only through a live syscall path. Only the RPL is consulted -- index and
 * table bits carry no privilege information, so a selector with high bits
 * set and RPL 3 is still a ring-3 caller.
 *
 * Declared here but DEFINED in task.c rather than written inline, because
 * the selector constants live in the x86-only gdt.h and task.h is included
 * almost everywhere -- including by the user-ABI certifier, which compiles
 * this header standalone. Keeping the arch dependency on the .c side is
 * also what Gate 7 (architecture neutrality) asks for. */
int task_utest_cs_is_user(uint64_t cs);

/* Note a syscall arriving from ring 3 against the CURRENT task, given the
 * saved CS of the code that issued it. Marks nothing when the selector's
 * RPL is not 3, so a kernel-issued call through the same gate can never
 * manufacture ring-3 evidence. Every ring-3 syscall entry calls this (INT
 * 0x80, INT 0x2E, SYSCALL fast path); keeping the RPL rule in ONE place is
 * why it takes the selector rather than each caller testing it. */
void task_utest_note_user_entry(uint64_t cs);
#define TASK_UTEST_NOTE_USER_ENTRY(cs) task_utest_note_user_entry(cs)

/* Report ONCE if the caller is running anywhere but the BSP, and return
 * non-zero when it IS on the BSP. A detector for the single-dispatch
 * invariant the loader-evidence ordering leans on, not a barrier that makes
 * it hold -- see the comment at the definition.
 *
 * Callers whose target is resolved through the global current_task cursor
 * must use the return value to SUPPRESS their write off-BSP, because that
 * write would otherwise land in another child's slot. Callers handed an
 * explicit task pointer mark unconditionally; their attribution is correct
 * on any CPU and only the report is at stake. */
/* Passed as `pid` by the one caller that genuinely cannot name a task --
 * ring-3 syscall entry, whose only route to a pid is the cursor it is
 * checking the trustworthiness of. UINT32_MAX is never a valid slot index
 * (TASK_MAX bounds every real pid), so it cannot collide with one. */
#define TASK_UTEST_PID_UNKNOWN 0xFFFFFFFFu
int task_utest_report_nonbsp_dispatch(uint32_t pid, const char *where);

/* KERNEL_TESTS-only spawn entry point: identical to task_create() except
 * the new task's capture fields are armed (active=1, owner=own pid) and its
 * loader inputs published BEFORE the task itself is, closing the
 * publish-before-arm race a plain task_create() plus a post-hoc field-set
 * would leave open. The only caller is the user-mode test launcher
 * (test_usermode.c u_spawn_one()).
 *
 * test_path and expect_digest are the binary this invocation must load and
 * the identity its plan froze; both may be NULL, which the loader treats as
 * fail-closed rather than as permission to execute. */
int task_create_captured(task_entry_t entry, const char *name,
                         const char *test_path,
                         const uint8_t *expect_digest);
#else
#define TASK_UTEST_CAPTURE_RESET(tp) ((void)0)
#define TASK_UTEST_CAPTURE_INHERIT(childp, parentp) ((void)0)
/* task_cleanup calls this unconditionally, so the release flavor needs the
 * no-op arm exactly as the other two do -- the capture fields do not exist
 * in a build with the launcher pruned out. */
#define TASK_UTEST_CAPTURE_UNLINK(tp) ((void)0)
/* Same reason as the capture no-ops: the constructors and the two kernel
 * evidence sites (scheduler adoption, ring-3 syscall entry) call these
 * unconditionally, and the record does not exist in a build with the
 * launcher pruned out -- so the release flavor pays nothing, which is the
 * whole reason the record is KERNEL_TESTS-gated. */
/* Each discards its ARGUMENT rather than expanding to a bare ((void)0), so
 * the release flavor evaluates exactly what the test flavor does. Every
 * current call site passes a side-effect-free expression, so the two shapes
 * are equivalent today -- but a future site passing `&tasks[next++]` would
 * silently behave differently between flavors, which is the kind of
 * divergence a release-only build failure has already been paid for once
 * in this section. */
#define TASK_UTEST_LOADER_RESET(tp) ((void)(tp))
#define TASK_UTEST_LOADER_MARK_ADOPTED(tp) ((void)(tp))
#define TASK_UTEST_LOADER_MARK_ENTERED_USER(tp) ((void)(tp))
#define TASK_UTEST_NOTE_USER_ENTRY(cs) ((void)(cs))
#endif /* KERNEL_TESTS */

/* --- API --- */

/* Initialize the scheduler (makes the current execution context PID 0).
 * Returns BOOT_OK on success. */
boot_result_t task_init(void);

/* Assign the SYSTEM primary token to PID 0 (the initial system process).
 * Called from boot_phase3 immediately after task_init(), once ObpTokenType is
 * registered and before any later kernel task is created -- descendants inherit
 * their parent's token at fork/create time, so PID 0 must own one first. */
void task_assign_initial_token(void);

/* Create a new kernel thread. Returns PID or -1 on failure. */
int task_create(task_entry_t entry, const char *name);

/* Default PKRU value: key 0 full access, keys 1-15 access-disabled. */
#define THREAD_PKRU_DEFAULT  0x55555554u

/* Allocate and initialize a thread's XSAVE/FXSAVE area (lazy, on first FPU use
 * or fork inheritance). Returns 0 on success, -1 on allocation/alignment failure. */
int thread_alloc_xsave(struct thread *thr);

/* Free a thread's XSAVE/FXSAVE area and reset its FPU/PKRU state. Idempotent. */
void thread_free_xsave(struct thread *thr);

/* Legacy main-thread wrapper delegating to thread_alloc_xsave(&t->threads[0]). */
void task_alloc_xsave(struct task *t);

#ifdef KERNEL_TESTS
/* Arm a target-scoped countdown of forced XSAVE allocation failures for
 * fail-closed #NM and fork tests. Only `target` consumes the countdown. */
void     sched_test_fail_next_xsave_alloc(struct thread *target, uint32_t count);
uint32_t sched_test_xsave_fail_remaining(void);
uint64_t sched_test_xsave_live_pages(void);
uint64_t sched_test_xsave_free_events(void);
uint64_t sched_test_xsave_alloc_attempts(void);
uint32_t sched_test_last_nm_cpl(void);
#endif

/* Voluntarily yield the CPU to the next ready task. */
void yield(void);

/* Get the currently running task. */
struct task *task_current(void);

/* Snapshot the task's current working directory into `out` (NUL-terminated,
 * bounded by out_size) under cwd_lock. `t` NULL or out_size 0 yields "". */
void task_get_cwd(struct task *t, char *out, uint32_t out_size);

/* Commit `abs` (a canonical absolute path) as the task's cwd under cwd_lock.
 * Returns 0 on success, -1 if `abs` does not fit TASK_CWD_MAX. */
int task_set_cwd(struct task *t, const char *abs);

/* Snapshot resource limit `resource` (a RLIMIT_* index) into *out under
 * rlimit_lock. Returns RLIMIT_OK, or RLIMIT_ERR_INVAL for a NULL arg or a
 * resource index outside [0, RLIM_NLIMITS) (in which case *out is zeroed). */
int task_rlimit_get(struct task *t, int resource, rlimit_t *out);

/* Validate and commit a new limit for `resource` under rlimit_lock. Policy:
 *   - nl->rlim_cur must be <= nl->rlim_max              -> RLIMIT_ERR_INVAL
 *   - RAISING the hard limit (rlim_max) above its current value requires
 *     caller_privileged != 0                            -> RLIMIT_ERR_PERM
 *   - lowering either limit is always permitted (an unprivileged lower of the
 *     hard limit is irreversible, matching getrlimit(2))
 * caller_privileged is precomputed at the syscall/NT boundary via
 * SeSinglePrivilegeCheck(&SeIncreaseQuotaPrivilege, previous_mode); passing it in
 * keeps this helper free of any security-header dependency and directly testable.
 * Returns RLIMIT_OK on commit, or a RLIMIT_ERR_* code (nothing is written on error). */
int task_rlimit_set(struct task *t, int resource, const rlimit_t *nl,
                    int caller_privileged);

/* Copy `parent`'s entire rlimit array into a fresh (unpublished) `child` slot,
 * snapshotting the parent under its rlimit_lock. Called on every process-creation
 * path so a child inherits (never resets) its creator's limits; copying all
 * RLIM_NLIMITS entries also guarantees a reused slot carries no prior tenant's
 * limits. `child` must not be schedulable yet (no lock is taken on it). */
void task_rlimit_inherit(struct task *child, struct task *parent);

/* Per-process mitigation policy (mitigation_flags). apply OR-sets bits
 * atomically (monotonic -- bits are never cleared); get is an acquire load.
 * Both are SMP-safe: a plain |= would drop a concurrent set. */
void     task_mitigation_apply(struct task *t, uint64_t add_mask);
uint64_t task_mitigation_get(struct task *t);
/* Apply a ProcessChildProcessPolicy request to t. Monotonic: a
 * NoChildProcessCreation request OR-sets MIT_NO_CHILD_PROCESS; a request that
 * omits the bit while it is already set is a clear attempt and is refused.
 * Returns 0 on success (set, or benign leave-unset), -1 if the request would
 * clear an already-set MIT_NO_CHILD_PROCESS. Consumed by unit tests + the
 * future ring-3 setter (currently deferred); no live ring-3 caller today. */
int      task_mitigation_child_set(struct task *t, uint32_t child_flags);

/* Resolve `in` (relative or absolute) against `t`'s cwd into a canonical
 * absolute path `out`. Handles drive-relative "X:tail" / bare "X:" by consulting
 * the current drive's remembered directory: `t`'s cwd when its drive matches,
 * else the hidden "=X:" env variable, else the "X:\" root (TODO-22 s12). Returns
 * 0 on success, -1 on invalid input / overflow. Explicit-task form so the
 * resolver is unit-testable against a fixture task without task_current(). */
int task_resolve_path_for(struct task *t, const char *in, char *out,
                          uint32_t out_size);

/* Resolve `in` against the CURRENT task's cwd (task_resolve_path_for over
 * task_current()). The single entry point every NT pathname syscall uses so
 * relative paths resolve consistently. Returns 0 on success, -1 on failure. */
int task_resolve_path(const char *in, char *out, uint32_t out_size);

/* Get total number of tasks (including dead ones). */
uint32_t task_count(void);

/* Get a task by PID. Returns NULL if invalid. */
struct task *task_get_by_pid(uint32_t pid);

/* --- Process accounting metrics (CPU / I/O / wakeup / timer) -------------
 * The instrumentation seams for the metrics documented on struct task. Each is
 * the SINGLE canonical counting point for its event; adding a second caller at
 * another layer double-counts and silently inflates every derived rate.
 *
 * All three are lock-free RELAXED atomic increments and take no allocation, no
 * lock, and no log, so they are safe in interrupt context and beneath a caller's
 * spinlock -- which they must be, since the wake grant is counted while the
 * waking primitive still holds its own lock. A NULL task is a no-op, so a
 * counting site never has to pre-validate a lookup that may have raced a death.
 */

/* Count one COMPLETED read / write of `bytes` bytes. Call at EVERY successful
 * completion regardless of what backs the handle -- file, pipe, or device --
 * because these counters describe the PROCESS's I/O, not one subsystem's.
 * Missing a backing kind does not merely lose those events: it makes the whole
 * per-process and per-job breakdown wrong for any workload that uses it (a
 * pipe-heavy process reporting zero I/O). A zero or negative transfer is not a
 * completion and must not be passed here. */
void task_acct_note_read_io(struct task *t, uint64_t bytes);
void task_acct_note_write_io(struct task *t, uint64_t bytes);

/* Count one COMPLETED device-control operation and the bytes it moved. Call
 * once at completion, never at submission: a control that fails after issue
 * still occupied the device (so it counts as an op) but moved nothing. */
void task_acct_note_control_io(struct task *t, uint64_t bytes);

/* Count one wait grant: `prev_state` is the thread's state BEFORE it was set to
 * THREAD_READY, and only THREAD_BLOCKED counts. Taking the previous state as an
 * argument (rather than reading it here) keeps the check on the caller's side of
 * its own lock, where the transition is atomic with respect to other wakers. */
void task_acct_note_wakeup(struct task *t, uint32_t prev_state);

/* Count one timer OBJECT creation. Not called on arm or rearm. */
void task_acct_note_timer_create(struct task *t);

/* THE wait-grant seam: make `thread_idx` of `t` runnable and count the wakeup
 * iff THIS caller is the one that actually took it out of BLOCKED. Every
 * synchronization primitive that releases a waiter (event, semaphore, mutex,
 * condvar, rwlock, object-manager mutant) goes through here, so the transition
 * and its accounting cannot drift apart -- an open-coded `state = THREAD_READY`
 * at a wait-grant site is a counting bug.
 *
 * Sites that reach READY WITHOUT satisfying a wait -- thread creation and the
 * scheduler's preemption requeue -- deliberately do NOT call this: they assign
 * the state directly, because no waiter was granted anything.
 *
 * THE TRANSITION IS CLAIMED WITH A CAS, AND A LOST CLAIM CHANGES NOTHING. None
 * of these primitives serializes its wake path under a spinlock (event,
 * semaphore, mutex, condvar, and rwlock have no lock at all), so two CPUs
 * waking the same waiter would both observe THREAD_BLOCKED under a plain
 * read-then-write. The compare-exchange makes exactly one of them the winner.
 *
 * A FAILED CAS MUST NOT STORE. The open-coded assignments this replaced set
 * THREAD_READY unconditionally, which is only safe while nothing else can move
 * the thread concurrently: once a winner exists, the loser's store would race
 * the scheduler and could push a thread that has already advanced to
 * THREAD_RUNNING back to THREAD_READY -- scheduling it twice -- or resurrect
 * one that reached THREAD_DEAD/THREAD_FREE. Only a BLOCKED thread is waiting
 * for a grant, so a non-BLOCKED target means there is nothing to grant.
 *
 * KNOWN PRE-EXISTING RACE, NOT introduced or worsened here: the wait paths
 * publish a waiter into the primitive's queue BEFORE setting THREAD_BLOCKED, so
 * a waker running in that window finds the thread not yet blocked. This seam
 * does nothing (the wake is lost); the unconditional store it replaced also
 * lost it, because the waiter's own THREAD_BLOCKED store immediately overwrote
 * the READY the waker had just written. Closing it needs a per-primitive wait
 * lock covering predicate, state, and queue as one transaction -- owned by the
 * scheduler's wait/wake transaction-locking work, not by accounting
 * instrumentation. Do not read the CAS as proof the window is closed. */
static inline void task_wake_thread(struct task *t, uint32_t thread_idx)
{
    struct thread *thr;
    uint64_t flags;
    int woke = 0;

    if (!t || thread_idx >= t->num_threads)
        return;

    thr = &t->threads[thread_idx];
    spin_lock_irqsave(&thr->apc_lock, &flags);
    if (__atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
        if (thr->suspend_count > 0) {
            /* Synchronization wait is satisfied, but thread remains suspended:
             * clear suspended_while_blocked so final NtResumeThread readies it. */
            thr->suspended_while_blocked = 0;
        } else {
            uint32_t expected = THREAD_BLOCKED;
            if (__atomic_compare_exchange_n(&thr->state, &expected,
                                            (uint32_t)THREAD_READY, 0 /* strong */,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                woke = 1;
            }
        }
    }
    spin_unlock_irqrestore(&thr->apc_lock, flags);

    if (woke) {
        task_acct_note_wakeup(t, THREAD_BLOCKED);   /* sole winner counts */
        sched_enqueue_thread(thr);
    }
}

/* Read every cumulative metric under one timestamp. `out` is fully written (or
 * fully zeroed when `t` is NULL) so a caller never derives a rate from a
 * partially filled sample. */
void task_acct_sample(const struct task *t, task_acct_sample_t *out);

/* Capture the join-time baseline used for job membership-interval accounting.
 * The caller must hold the lock under which the membership is published, so the
 * baseline is visible to any collector that can see the membership. */
void task_acct_capture_base(const struct task *t, struct task_acct_base *out);

/* Cumulative metrics minus a baseline: what the task accumulated since the
 * baseline was captured. Saturates at zero rather than wrapping, so a counter
 * that was reset underneath a live baseline reports no contribution instead of
 * an astronomically large one. */
void task_acct_delta_since(const struct task *t, const struct task_acct_base *base,
                           struct task_acct_base *out);

/* The pure arithmetic behind task_acct_delta_since, split out so the
 * field-by-field subtraction can be exercised against synthetic values without
 * a live task. Eight independent saturating subtractions is exactly the shape
 * where a copy/paste field swap hides, and a test driving a real task can only
 * move the fields it can provoke. `base` may be NULL (the whole of `now`). */
void task_acct_delta_fields(const struct task_acct_base *now,
                            const struct task_acct_base *base,
                            struct task_acct_base *out);

/* Create a kernel task in suspended state (not yet enqueued). Call
 * task_resume_initial(pid) after publishing external pointers (e.g. workqueue
 * worker_pid) to make it runnable without a startup race. */
int task_create_suspended(task_entry_t entry, const char *name);
void task_resume_initial(uint32_t pid);

/* Wake any parent task blocked in task_waitpid(pid). Shared across normal
 * return, task_exit, task_terminate_remote, and fatal signals. */
void task_wake_waiting_parent(uint32_t pid);

/* Wake any sibling threads blocked in thread_join(tid). Shared across
 * thread_exit and NtTerminateThread. */
void thread_wake_joiners(struct task *t, uint32_t tid);

/* Sentinel thread ID for the dedicated always-runnable idle thread. */
#define SCHED_IDLE_TID  0xFFFFFFFFu

/* Enable/disable preemptive scheduling. */
void scheduler_enable(void);
void scheduler_disable(void);

/* Called from PIT IRQ handler -- preemptive round-robin.
 * Returns the (possibly new) interrupt frame pointer to restore. */
struct interrupt_frame;
uint64_t schedule(struct interrupt_frame *frame);

/* --- Process lifecycle --- */

/* Fork the current task. Returns child PID to parent, 0 to child, -1 on error.
 * 'frame' is the parent's interrupt frame (from the syscall). */
int task_fork(struct interrupt_frame *frame);

/* Caller-owned staging-buffer ownership token for task_exec().
 *
 * task_exec's caller reads the binary into a staging buffer and owns it. On a
 * SUCCESSFUL exec the caller never runs again: publication makes the new ring-3
 * frame scheduler-visible and re-enables interrupts, so a tick can switch the
 * task into the new image before task_exec even returns, and the caller's free
 * is simply never reached. SYS_EXEC escapes that only by accident of running
 * with IF=0 (INT 0x80 is an interrupt gate); every kernel-launcher caller runs
 * in ordinary thread context with interrupts enabled and does race it.
 *
 * The token closes that by handing task_exec an allocator-specific release it
 * performs itself, after its last read of 'data' and BEFORE publication -- the
 * one point where the buffer is provably dead and the caller is provably still
 * running. 'release' is invoked at most once and the token clears itself first,
 * so task_exec's release and the caller's own task_exec_staging_release() after
 * the call cannot double-free: exactly one of them does the work on every path.
 *
 * The two shapes in tree: kmalloc (ptr) and pmm_alloc_contiguous (phys+pages).
 * A caller with nothing to release passes NULL. */
struct task_exec_staging;
typedef void (*task_exec_release_fn)(struct task_exec_staging *st);

struct task_exec_staging {
    task_exec_release_fn release;  /* cleared once consumed; NULL = nothing owed */
    void      *ptr;                /* kmalloc shape: buffer to kfree */
    uintptr_t  phys;               /* pmm shape: base physical address */
    uint32_t   pages;              /* pmm shape: frame count */
};

/* Release the staging buffer if it has not been released yet. Idempotent by
 * construction: the release hook is cleared BEFORE it is invoked, so a second
 * call (or a caller that always calls it after task_exec, which is the intended
 * shape) is a no-op. NULL token is a no-op. */
void task_exec_staging_release(struct task_exec_staging *st);

/* Release hook for the kmalloc shape -- kfree(st->ptr). Shared by the three
 * kmalloc-based callers so the shape exists once, not three times. */
void task_exec_staging_kfree(struct task_exec_staging *st);

/* Exec: load an ELF binary and replace the current task's code.
 * 'data' is the raw ELF file, 'size' is its length.
 * 'staging' is the caller's ownership token for 'data' (see above); it may be
 * NULL when the caller owns nothing. On SUCCESS task_exec releases it just
 * before publication; on every failure return it is left untouched and the
 * caller still owns the buffer (its image is intact, or destroyed with the
 * caller running on its own kernel stack -- either way it can still free).
 * Callers must call task_exec_staging_release() after task_exec regardless of
 * the result; it is a no-op when task_exec already released.
 *
 * THREE outcomes, and a caller that only tests for -1 is wrong:
 *   0                          success. The task is published; on the syscall
 *                              path route the return through
 *                              task_exec_take_pending_frame().
 *   -1                         pre-commit refusal. The image is INTACT and the
 *                              caller may report the error normally.
 *   TASK_EXEC_IMAGE_DESTROYED  the image is GONE (past the commit point). The
 *                              caller MUST release its staging and then
 *                              task_exit(TASK_EXIT_EXEC_IMAGE_DESTROYED); it
 *                              must never return toward ring 3. */
int task_exec(const uint8_t *data, uint64_t size,
              struct task_exec_staging *staging);

/* task_exec with a claim the caller took (exec_reserve) before it changed
 * anything of its own, so a taken span refuses before, say, argv is replaced.
 * task_exec takes the claim over at its own claim point (clearing *claim);
 * on a return before that point the caller still holds it, so the caller
 * calls exec_release(claim) after this returns, whatever the result. A NULL
 * claim or one holding nothing is task_exec. */
struct exec_ticket;
#ifdef KERNEL_TESTS
/* The commit of an exec alone: the calling task moves into `root` (0 = the
 * kernel's) and the address space it leaves goes, with all it had. */
void task_exec_test_replace_root(uintptr_t root);
/* The address space an exec builds for an image of that kind. */
uintptr_t task_exec_test_address_space(int is_pe);
#endif
int task_exec_claimed(const uint8_t *data, uint64_t size,
                      struct task_exec_staging *staging, struct exec_ticket *claim);

/* Adopt a pending exec frame on the syscall-return path.
 *
 * task_exec() publishes the new ring-3 frame and sets exec_pending, expecting
 * the next context switch to adopt it. A synchronous SYS_EXEC has no such
 * switch guaranteed, so its handler MUST route its return through this helper:
 * otherwise, when no tick lands in the window, the stub iretqs back to the
 * pre-exec RIP over the freshly loaded image and the task executes garbage.
 *
 * Returns the frame pointer the ISR stub should iretq from -- the exec frame
 * when one is pending, otherwise 'frame' unchanged. Safe (and a no-op) to call
 * from any syscall-return path; only the exec'ing task can see its own flag. */
uint64_t task_exec_take_pending_frame(struct interrupt_frame *frame);

/* Exit the current task with a status code.
 * Wakes any parent waiting via waitpid. */
/* task_exec() return value meaning "the image is GONE".
 *
 * Past task_exec's commit point the calling task's image has been replaced
 * with zeroed private frames, so there is nothing to resume: the task MUST NOT
 * reach ring 3 again. task_exec cannot simply call task_exit() itself, because
 * every caller still owns the staging buffer it read the binary into and frees
 * it only after task_exec returns -- terminating inside would strand that
 * buffer on every failed exec, which a loop of failing fork+execs turns into
 * an unbounded kernel-memory leak.
 *
 * So the contract is explicit instead: on this value the KERNEL caller (which
 * is running on its own kernel stack, not ring 3 -- returning to it is safe)
 * must release its buffer and then call task_exit(). Returning to ring 3 with
 * this value is a bug. A plain -1 keeps its old meaning: the exec failed
 * before the commit point and the task's image is intact, so the caller may
 * report the error normally. */
#define TASK_EXEC_IMAGE_DESTROYED (-2)

/* ---- Reserved exit statuses for KERNEL-ORIGINATED terminations -----------
 *
 * A parent reading waitpid gets a raw int32, so every producer of an exit
 * status shares one number space. Two regions are already spoken for: signal
 * deaths use -(signum) (`signal.c`, so -1 through -64), and ordinary
 * applications return small non-negative codes. A kernel-originated
 * termination that wants to NAME its cause must therefore sit outside both, or
 * it is not a cause at all -- the first attempt at this used -2, which is
 * exactly SIGINT.
 *
 * Reserve a block well below the signal range. Add new reasons here, never as
 * a bare literal at the call site. */
#define TASK_EXIT_REASON_BASE           (-1000)

/* Layer 1: the reserved block must stay clear of the signal range, which is
 * what -(signum) consumes. This invariant has already failed once unprotected
 * (the first attempt used -2, i.e. SIGINT), so it is pinned rather than
 * described. SIG_MAX is the largest signal number signal.c can negate. */
_Static_assert(TASK_EXIT_REASON_BASE < -(int)SIG_MAX,
               "kernel exit-reason block overlaps the -(signum) range");

/* THE reserved reasons, as one table: X(NAME, ORDINAL, "why").
 * TASK_EXIT_<NAME> == TASK_EXIT_REASON_BASE - ORDINAL. Everything else in
 * this block (the constants, the count, _LAST, the per-reason range and
 * ordinal checks, the classifier bounds and the name lookup) is GENERATED from
 * these rows, so a reason cannot be added without its bookkeeping: before the
 * table, a reason defined as TASK_EXIT_REASON_LAST - 1 without bumping the
 * count built clean and classified as an application status.
 *
 * Add a reason as a new LAST row with the next ordinal. Ordinals are the
 * published values (TASK_EXIT_EXEC_IMAGE_DESTROYED is in the ring-3 ABI via
 * scripts/gen-user-abi.py, which reads the enum from clang's AST), so the
 * check below refuses a row whose ordinal is not its 1-based row position:
 * a duplicate, a gap or a reorder fails the build instead of renumbering a
 * published value.
 *
 *  EXEC_IMAGE_DESTROYED  a post-commit exec destroyed the task's image, so
 *                        there is nothing to return to; lets a parent tell
 *                        "the exec commit point killed my child" from a kill,
 *                        a signal or the child's own exit.
 *  UTEST_IDENTITY        the usermode test launcher's loader refused a planned
 *                        binary whose bytes no longer matched the identity the
 *                        plan froze. Its first version was -7, a signal-range
 *                        value.
 *  UTEST_TIMEOUT         the launcher killed a binary for outrunning its wall
 *                        clock. Assigned by the LAUNCHER (u_wait_with_timeout),
 *                        and it deliberately OVERWRITES SIGKILL's -9. Its first
 *                        life was -6, inside the SIGABRT range.
 *  UTEST_REAPED          the launcher's run-boundary fence reaped a task that
 *                        inherited a binary's output capture through fork() and
 *                        outlived it. Not the timeout: a descendant has no wall
 *                        clock of its own.
 *  UTEST_STALLED         the launcher stopped waiting because the MONOTONIC
 *                        CLOCK stopped advancing, a statement about the
 *                        machine rather than the binary. */
#define TASK_EXIT_REASONS(X)                                                  \
    X(EXEC_IMAGE_DESTROYED, 1)                                                \
    X(UTEST_IDENTITY,       2)                                                \
    X(UTEST_TIMEOUT,        3)                                                \
    X(UTEST_REAPED,         4)                                                \
    X(UTEST_STALLED,        5)

/* The constants. An enum, so the compiler, not a hand-kept list, owns their
 * values; a duplicate NAME is a redeclaration error. */
enum {
#define TASK_EXIT_REASON_CONST(name, ord) \
    TASK_EXIT_##name = TASK_EXIT_REASON_BASE - (ord),
    TASK_EXIT_REASONS(TASK_EXIT_REASON_CONST)
#undef TASK_EXIT_REASON_CONST
};

/* The row positions, 0-based, and from them the count. */
enum {
#define TASK_EXIT_REASON_ROW(name, ord) TASK_EXIT_REASON_ROW_##name,
    TASK_EXIT_REASONS(TASK_EXIT_REASON_ROW)
#undef TASK_EXIT_REASON_ROW
    TASK_EXIT_REASON_COUNT
};

/* The lowest value in use, which bounds the classifier. Derived, so it cannot
 * disagree with the table. */
#define TASK_EXIT_REASON_LAST  (TASK_EXIT_REASON_BASE - TASK_EXIT_REASON_COUNT)

/* Per row: the ordinal is the row's 1-based position. Together with the
 * enum's single-definition rule this makes the values dense, distinct and in
 * [LAST, BASE - 1], so the range and distinctness of every reason, present and
 * future, follows from the two endpoint checks below rather than from lists
 * someone has to remember to extend. */
#define TASK_EXIT_REASON_ORD_CHECK(name, ord)                                 \
    _Static_assert((ord) == TASK_EXIT_REASON_ROW_##name + 1,                 \
                   "TASK_EXIT_" #name ": its ordinal is not its 1-based row " \
                   "position (duplicate, gap or reorder in TASK_EXIT_REASONS)");
TASK_EXIT_REASONS(TASK_EXIT_REASON_ORD_CHECK)
#undef TASK_EXIT_REASON_ORD_CHECK

/* Classify a raw waitpid status, so a consumer never hand-rebuilds the
 * boundary. Linux's real answer to this problem is not its bit layout but the
 * WIFEXITED / WIFSIGNALED / WEXITSTATUS macro API on top of it; this kernel
 * hands the parent one raw int32 shared by application codes, -(signum), and
 * the reserved block, so the predicate belongs HERE and exactly once. It is
 * not decoration: the boundary has been re-derived by hand twice and got it
 * wrong both times -- the first reason used -2 (SIGINT) and the usermode
 * timeout marker spent its whole first life at -6, inside the SIGABRT range.
 *
 * FUNCTIONS, not macros, and that is the point rather than a style choice.
 * As macros each predicate evaluates its argument twice and the app-status
 * one up to four times, so the natural-looking
 * task_exit_is_app_status(task_waitpid(pid)) would reap the child
 * repeatedly -- the second call onward returning -1, which then classifies
 * as an ordinary application exit. Taking a plain
 * int32_t makes single evaluation the compiler's problem, not the caller's.
 *
 * The three cases are exhaustive and disjoint over int32_t: a kernel reason
 * sits in [LAST, BASE-1], a signal death in [-(SIG_MAX-1), -1], and anything
 * else is the application's own status. */
static inline int task_exit_is_kernel_reason(int32_t status)
{
    return status <= (int32_t)(TASK_EXIT_REASON_BASE - 1)
           && status >= (int32_t)TASK_EXIT_REASON_LAST;
}

static inline int task_exit_is_signal(int32_t status)
{
    return status < 0 && status > -(int32_t)SIG_MAX;
}

static inline int task_exit_is_app_status(int32_t status)
{
    return !task_exit_is_kernel_reason(status) && !task_exit_is_signal(status);
}

/* The two kernel classes must not overlap, or the predicates above are worse
 * than nothing -- a status answering yes to both would be classified by
 * whichever test a given caller happened to run first. Checked at both block
 * endpoints, which are the only places the ranges could meet. */
/* The two kernel classes must not overlap, or the predicates above are worse
 * than nothing -- a status answering yes to both would be classified by
 * whichever test a given caller happened to run first. Checked at both block
 * endpoints, which are the only places the ranges could meet; the per-row
 * ordinal check puts every reason between them. */
_Static_assert((int)TASK_EXIT_REASON_LAST < -(int)SIG_MAX
                   && (int)(TASK_EXIT_REASON_BASE - 1) < -(int)SIG_MAX,
               "the reserved block overlaps the -(signum) range at an "
               "endpoint, so a status would classify as both");

/* The reason's name ("TASK_EXIT_UTEST_TIMEOUT"), or NULL for a status that is
 * not a reserved reason. For diagnostics that must name a cause rather than
 * print a number a reader has to look up. */
static inline const char *task_exit_reason_name(int32_t status)
{
    switch (status) {
#define TASK_EXIT_REASON_NAME(name, ord) \
    case TASK_EXIT_##name: return "TASK_EXIT_" #name;
    TASK_EXIT_REASONS(TASK_EXIT_REASON_NAME)
#undef TASK_EXIT_REASON_NAME
    default: return (const char *)0;
    }
}

#ifdef KERNEL_TESTS
/* Test seam over the internal kernel-stack free helper, so the reclamation
 * test exercises the production allocator discrimination and the
 * uninstall-guard-before-PMM-free ordering rather than a copy of them.
 * Takes the STACK base (guard page sits at base - 4096), matching what
 * task.stack_base / task.stack_pending_free hold. */
void task_test_free_kernel_stack(uint8_t *stack_base);
#endif

void task_exit(int32_t status);

/* Fault-originated task termination: identical to task_exit() except it skips
 * synchronous serial klog() so an IRQ-off #PF handler can never block on a
 * stalled UART before waking parent waiters and yielding. */
void task_exit_from_fault(int32_t status);

/* Centralized remote-death transition for killing ANOTHER task (never the
 * caller). Idempotent: a no-op if the target is already TASK_DEAD. Performs the
 * full teardown that a remote kill must do without running the target's
 * task_exit -- mark TASK_DEAD + exit status, drop the syscall-filter count,
 * mark the OB process object dead, and detach any Job Object membership. Used
 * by NtTerminateProcess and NtTerminateJobObject; the target notices the state
 * at its next kernel entry (coordinated cross-CPU teardown is tracked
 * separately). Safe to call at elevated IRQL (takes only irqsave locks). */
void task_terminate_remote(struct task *t, int32_t exit_code);

/* Release every resource reclaimable at a process's DEAD transition, shared by
 * ALL death paths (explicit exit, normal entry return, remote kill, fatal
 * signal): drop the syscall-filter count, mark the OB process object dead,
 * detach any Job Object membership, and reap any leaked timer-resolution
 * request. Idempotent per sub-call. The caller owns the TASK_DEAD state store;
 * this only frees resources that do NOT need the off-CPU reap barrier (stacks,
 * CR3, PEB/TEB are freed later in task_cleanup). Log-free by contract -- callers
 * may run at raised IRQL where klog could block on a disk flush. */
void task_death_teardown(struct task *t);

/* Wait for a child task to exit. Returns exit status, or -1 on error. */
int32_t task_waitpid(uint32_t child_pid);

/* Clean up a dead task's resources (free stacks). */
void task_cleanup(uint32_t pid);

/* Reclaim an unpublished tail task slot after a failed construction (e.g.
 * NtCreateProcess failing unveil inheritance before exposing the PID). */
/* Create an NT process privately: pre-allocated canonical PROCESS_OBJECT,
 * unveil inheritance, optional handle-table inheritance, and syscall-filter
 * attachment all complete BEFORE num_tasks++ publishes the PID. */
int task_create_nt_process(const char *name, uint32_t inherit_handles,
                           void *prealloc_po,
                           struct syscall_filter *inherited_filter);
/* Monotonic generation incremented on every task slot publication (used by
 * ob_job accounting collector to detect out-of-order lower-PID publications). */
uint64_t task_publish_gen(void);

/* Exactly-once unwind of an in-flight private task/fork construction if the
 * constructing thread is terminated before publication. */
void task_abort_create_txn(struct thread *thr);
void task_create_txn_arm_nt(int32_t caller_handle, void *caller_po, void *inherited_filter);

void task_reclaim_unpublished_slot(uint32_t pid);

/* --- Thread API --- */

/* Create a new kernel-mode thread within the current task.
 * Builds a ring-0 interrupt frame (CS=GDT_KERNEL_CODE, SS=GDT_KERNEL_DATA).
 * Returns thread ID (>= 1) or -1 on failure.
 * Thread shares PID and address space with parent task. */
int kthread_create(thread_entry_t entry, void *arg, uint32_t stack_size);

/* Create a new user-mode thread within the current task.
 * Builds a ring-3 interrupt frame (CS=GDT_USER_CODE|3, SS=GDT_USER_DATA|3).
 * Allocates per-thread kernel stack (PMM, 8 KiB + guard) and user stack
 * (PMM + vmm_map_user_range, USER_STACK_SIZE) in the parent's per-process PML4.
 * Requires the parent task to have a PEB (user task); rejects kernel tasks.
 * Returns thread ID (>= 1) or -1 on failure. */
int uthread_create(thread_entry_t entry, void *arg, uint32_t user_stack_size);

/* Legacy wrapper -- dispatches to uthread_create if task has PEB, else kthread_create.
 * Kept for back-compat with existing test code. */
int thread_create(thread_entry_t entry, void *arg, uint32_t stack_size);

/* The same, and `suspended` leaves the thread for NtResumeThread to start. */
int thread_create_state(thread_entry_t entry, void *arg, uint32_t stack_size, int suspended);

/* One thread at a time makes, reaps, ends or suspends another thread of the
 * current process, so none is ended or held with a thread half made. */
void thread_change_begin(void);
void thread_change_end(void);

/* Exit the current thread with a status code.
 * Wakes any thread blocked in thread_join(). */
void thread_exit(int32_t status);

/* Block until the specified thread exits. Returns exit status, or -1 on error. */
int32_t thread_join(uint32_t thread_id);

/* Voluntarily yield the CPU to the next ready thread.
 * (This is the same as yield() -- threads and tasks share the scheduler.) */
void thread_yield(void);

#ifdef KERNEL_TESTS
/* ---- Site-targeted fault injection (test flavor only) ----
 *
 * An ordinal countdown can only say "fail the N-th allocation", and N drifts
 * whenever any code on the path gains or loses an allocation. These helpers
 * let a test name the allocation instead. Allocation sites opt in by
 * bracketing the call with fault_site_enter()/fault_site_restore(); the
 * allocator gates ask fault_site_claim() whether THIS allocation is the
 * armed one.
 *
 * The arm word is task-owned and the current-site marker is thread-owned, so
 * the whole program survives CPU migration and no sibling thread can consume
 * another thread's injection. */
/* Mark the current thread as executing `site`; returns the previous site so
 * a nested annotation can restore it. No-op (returns FAULT_SITE_NONE) when
 * there is no current thread. */
uint32_t fault_site_enter(uint32_t site);

/* Restore the current thread's site marker to `saved`. */
void fault_site_restore(uint32_t saved);

/* Returns 1 exactly once if the calling thread's current site matches the
 * task's armed site for `alloc_tag`, atomically consuming the single shot.
 * Returns 0 otherwise -- including when no site is armed, which is what lets
 * the ordinal countdown path run unchanged. */
int fault_site_claim(uint32_t alloc_tag);

/* The allocator that OWNS a site (every site is reached through exactly
 * one), or 0 for FAULT_SITE_NONE and any out-of-range id. */
uint32_t fault_site_owner(uint32_t site);

/* Install a site arm for ONE allocator, replacing only that allocator's
 * previous site arm. Fails CLOSED: returns -1 for an invalid tag, for
 * FAULT_SITE_NONE, and for a site owned by the OTHER allocator -- all of
 * which would otherwise report success while installing nothing that could
 * ever be claimed. Use fault_site_arm_clear() to disarm. */
int fault_site_arm_set(uint32_t alloc_tag, uint32_t site);

/* Clear the calling task's site arm for ONE allocator. */
void fault_site_arm_clear(uint32_t alloc_tag);

/* Read one allocator's arm word: the packed FI_ARM_PACK value while armed,
 * 0 once an allocation has consumed it. This is the CONSUMED RECEIPT a
 * ring-3 regression needs: without it a test can only observe that some
 * operation failed, not that it failed at the site the test named -- an
 * unrelated failure would otherwise look identical to a hit. Returns 0 for
 * an invalid tag, which a caller distinguishes by having armed first. */
uint32_t fault_site_arm_peek(uint32_t alloc_tag);

/* Slot-reuse resets. Task slots and thread slots are recycled and this file
 * clears stale per-slot state field by field (there is no blanket memset),
 * so an arm left behind by a dead task would otherwise fire inside whatever
 * process next inherits the slot. Called from every create/fork path. */
static inline void fault_site_reset_task(struct task *t)
{
    uint32_t i;

    if (!t)
        return;
    for (i = 0; i < FI_ALLOC_COUNT; i++)
        __atomic_store_n(&t->fault_site_arm[i], 0u, __ATOMIC_RELEASE);
}
static inline void fault_site_reset_thread(struct thread *th)
{
    if (th)
        th->fault_site_current = FAULT_SITE_NONE;
}
#else /* !KERNEL_TESTS */
/* Release flavor: the site annotations compile to nothing, so an annotated
 * allocation site costs exactly zero instructions in a shipping kernel and
 * the call sites need no #ifdef of their own. */
static inline uint32_t fault_site_enter(uint32_t site)
{
    (void)site;
    return 0u;
}
static inline void fault_site_restore(uint32_t saved) { (void)saved; }
static inline void fault_site_reset_task(struct task *t) { (void)t; }
static inline void fault_site_reset_thread(struct thread *th) { (void)th; }
#endif /* KERNEL_TESTS */

/* Get the current thread within the current task.
 * Returns NULL if current task has no thread tracking (PID 0 boot). */
struct thread *thread_current(void);

/* Make the context switch give this thread the page table `root` (a physical
 * address) instead of its task's, until called with 0. The caller writes CR3
 * itself. A no-op before there are threads. */
void sched_set_root_override(uint64_t root);

/* Set the effective priority of a thread (0 = lowest, 31 = highest).
 * Also updates base_priority to the same value (permanent change).
 * For temporary boosts, write thread->priority directly. */
void thread_set_priority(uint32_t task_pid, uint32_t thread_id, uint32_t prio);

/* Boost a thread's effective priority if new_prio > current priority.
 * Used by mutex PI: does NOT change base_priority.
 * Returns 1 if the boost was applied, 0 if not needed. */
int thread_boost_priority(uint32_t task_pid, uint32_t thread_id, uint32_t new_prio);

/* Restore a thread's effective priority to its base_priority.
 * Called from mutex_unlock() to undo PI boosts. */
void thread_restore_priority(uint32_t task_pid, uint32_t thread_id);

/* --- TLS slot allocation (64 static + 1024 expansion) --- */

#define TLS_MINIMUM_AVAILABLE   64      /* static slots in TEB.TlsSlots[] */
#define TLS_EXPANSION_SLOTS     1024    /* expansion slots via TEB.TlsExpansionSlots */
#define TLS_MAXIMUM_AVAILABLE   1088    /* TLS_MINIMUM_AVAILABLE + TLS_EXPANSION_SLOTS */
#define TLS_EXPANSION_BITMAP_WORDS 16   /* 1024 / 64 = 16 uint64_t words */

/* Allocate a TLS slot. Returns slot index (0-1087) or -1 if all full.
 * Indices 0-63: static (TEB.TlsSlots). 64-1087: expansion (TEB.TlsExpansionSlots).
 * Expansion array demand-allocated on first index >= 64. */
int tls_alloc(uint32_t pid);

/* Free a TLS slot. Zeroes the slot in the thread's TEB. Returns 0 or -1. */
int tls_free(uint32_t pid, uint32_t index);

/* Get/Set TLS value for the current thread (kernel-side helper).
 * User-mode code reads/writes gs:[0x1480 + index*8] directly for 0-63,
 * or via TEB.TlsExpansionSlots[index - 64] for 64-1087. */
uint64_t tls_get_value(uint32_t pid, uint32_t index);
void tls_set_value(uint32_t pid, uint32_t index, uint64_t value);

/* --- Assembly (switch_context.asm) --- */

/* Switch from old_rsp to new_rsp. Saves callee-saved regs on old stack,
 * restores them from new stack, then returns into the new task. */
extern void switch_context(uint64_t *old_rsp, uint64_t new_rsp);

#ifdef KERNEL_TESTS
/* Reclaim a reaped, cleaned-up tail slot (pid == num_tasks - 1) so kernel
 * tests that exercise task_create() do not exhaust TASK_MAX=32 before UTEST
 * runs (until general scheduler task-slot reuse ships). */
void task_test_reclaim_tail_slot(uint32_t pid);
#endif
