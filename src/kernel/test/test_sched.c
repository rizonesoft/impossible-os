/* ============================================================================
 * test_sched.c -- Scheduler / threading unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/nt/service_numbers.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/ssdt.h"
#include "kernel/sched/workqueue.h"
#include "kernel/test/test.h"
#include "kernel/test/race_barrier.h"
#include "kernel/sched/task.h"
#include "kernel/sched/semaphore.h"
#include "kernel/mm/kstack.h"     /* kstack_alloc (exec stack reclaim) */
#include "kernel/mm/memmap.h"     /* MM_HHDM_BASE / MM_HHDM_END (high stacks) */
#include "kernel/mm/vmm.h"         /* vmm_guard_page_label */
#include "kernel/idt.h"           /* struct interrupt_frame (exec frame handoff) */
#include "libc/string.h"          /* memset -- zero a local frame fixture */
#include "kernel/nt/filetime.h"   /* NS_PER_FILETIME_TICK, FILETIME_* (accounting math) */
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_process.h"
#include "kernel/nt/zw.h"
#include "kernel/time/wall_clock.h" /* wall_clock_time_sourced (CreateTime stamp test) */
#include "kernel/sched/irql.h"
#include "kernel/sched/irql_store.h"
#include "kernel/sched/dpc.h"
#include "kernel/boot_timing.h"
#include "kernel/time/mono_clock.h"   /* a TSC the clock refuses */
#include "kernel/sched/dpc_config.h" /* DPC_BUDGET_* (watchdog sweep test) */
#include "kernel/sched/spinlock.h"   /* local_irq_save -- remote DPC IF check */
#include "kernel/sched/ktimer.h"
#include "kernel/sched/kinterrupt.h"
#include "kernel/sched/apc.h"
#include "kernel/drivers/lapic.h"   /* LAPIC_REG_TPR: the IRQL switch tests */
#include "kernel/mm/pmm.h"
#include "kernel/mm/tlb.h"
#include "kernel/mm/user_range.h"        /* pmm_get_free_frames -- exec stack reclaim */
#include "kernel/mm/heap.h"       /* kmalloc -- exec staging-token release shape */
#include "kernel/mm/vmm.h"        /* vmm_install/uninstall_guard_page */
#include "kernel/irq.h"
#include "kernel/timer.h"
#include "kernel/smp.h"
#include "kernel/types.h"
#include "kernel/sched/event.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_ns.h"
#include "kernel/ob/ob_mutex.h"
#include "kernel/ob/ob_process.h"
#include "kernel/cpuid.h"
#include "kernel/cpu_regs.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */

#define DPC_WORKER_BLOCK_WAIT_TICKS 200u
#define EVENT_SETTLE_SPINS 50000000u

/* Shared flag set by test thread to prove it ran */
static volatile int g_thread_ran = 0;

static volatile uint64_t g_thread_rsp;

static inline uint64_t test_read_rsp(void)
{
    uint64_t r;
    __asm__ volatile("mov %%rsp, %0" : "=r"(r));
    return r;
}

static int test_rsp_is_direct_map(uint64_t rsp)
{
    return rsp >= MM_HHDM_BASE && rsp < MM_HHDM_END;
}

/* Simple thread entry function */
static void test_thread_entry(void *arg)
{
    (void)arg;
    g_thread_rsp = test_read_rsp();
    g_thread_ran = 1;
}

/* Test: create a thread, verify it ran, and that it ran on a guarded
 * direct-map stack (kstack_alloc), never a heap or identity address. */
static void test_sched_create_thread(void)
{
    g_thread_ran = 0;
    g_thread_rsp = 0;
    int tid = kthread_create(test_thread_entry, NULL, 0);
    TEST_ASSERT(tid >= 0, "thread_create returns valid TID");
    if (tid >= 0) {
        thread_join((uint32_t)tid);
        TEST_ASSERT_EQ(g_thread_ran, 1, "thread ran");
        TEST_ASSERT(test_rsp_is_direct_map(g_thread_rsp), "kernel thread ran on a direct-map stack");
    }
}

/* task_create's stack is a kstack_alloc run: a direct-map address with a
 * labelled guard directly below, and the task's saved frame lies on it. Checked
 * on the kworker and DPC tasks boot already made through task_create, so the
 * test spends no task slot (slots are never reused yet). */
static void test_task_create_high_stack(void)
{
    uint32_t pid;
    int checked = 0;

    for (pid = 1; pid < TASK_MAX; pid++) {
        struct task *t = task_get_by_pid(pid);
        uintptr_t base;

        if (!t || !t->name || t->state == TASK_DEAD || !t->stack_base)
            continue;
        if (strcmp(t->name, "kworker") != 0 && strcmp(t->name, "dpc_thread") != 0)
            continue;
        base = (uintptr_t)t->stack_base;
        TEST_ASSERT(kstack_is_direct_map(base), "task_create stack is a direct-map address");
        TEST_ASSERT(vmm_guard_page_label(base - KSTACK_PAGE_SIZE) != (const char *)0,
                    "guard page below the task_create stack is registered");
        TEST_ASSERT(t->rsp >= base && t->rsp < base + TASK_STACK_SIZE,
                    "saved frame lies on the task's own stack");
        checked++;
    }
    TEST_ASSERT(checked >= 1, "boot created at least one task through task_create");
}

/* Test: exec_pending field exists and is 0 for the current task (not exec'd) */
static void test_exec_pending_state(void)
{
    /* The test runner runs as PID 0 (main) which has never been exec'd.
     * exec_pending should be 0 and exec_pending_tick should be 0. */
    struct task *t = task_get_by_pid(0);
    if (!t) {
        TEST_SKIP("task_get_by_pid(0) returned NULL");
        return;
    }
    TEST_ASSERT_EQ(t->exec_pending, 0, "PID 0 exec_pending is 0 (not exec'd)");
    TEST_ASSERT_EQ(t->exec_pending_tick, 0, "PID 0 exec_pending_tick is 0");
}

/* Test: the exec frame handoff is a pass-through when no exec is pending.
 *
 * Every syscall return on the INT 0x80 path now routes through
 * task_exec_take_pending_frame(). For all syscalls except a successful
 * SYS_EXEC the flag is clear and the helper MUST hand back the caller's own
 * frame byte-for-byte -- returning anything else would iretq the task from a
 * foreign (or NULL) frame. That pass-through is the property the other ~40
 * syscalls depend on, so it is the one worth pinning.
 *
 * No side effects on this path: with exec_pending == 0 the helper does a
 * single atomic load and returns, touching no TSS, MSR, or task state. The
 * pending branch cannot be unit-tested without programming TSS.rsp0 and
 * MSR_KERNEL_GS_BASE for real -- forbidden live-infrastructure mutation under
 * the test policy -- so it is covered by the user-mode fork+exec test
 * (test_process.exe) which regressed deterministically before this fix. */
static void test_exec_take_pending_frame_passthrough(void)
{
    struct task *t = task_current();
    struct interrupt_frame f;
    uint64_t got;

    if (!t) {
        TEST_SKIP("task_current() returned NULL");
        return;
    }
    if (t->exec_pending) {
        TEST_SKIP("current task has an exec pending");
        return;
    }

    /* Distinctive contents: proves the helper returns THIS frame, not merely
     * some non-NULL pointer, and that it leaves the frame unmodified. */
    memset(&f, 0, sizeof(f));
    f.rip = 0xDEAD0000BEEF1234ull;
    f.rsp = 0x0BADC0DE0000F00Dull;

    got = task_exec_take_pending_frame(&f);

    TEST_ASSERT_EQ(got, (uint64_t)(uintptr_t)&f,
                   "no exec pending: returns the caller's own frame");
    TEST_ASSERT_EQ(f.rip, 0xDEAD0000BEEF1234ull,
                   "no exec pending: frame rip left unmodified");
    TEST_ASSERT_EQ(f.rsp, 0x0BADC0DE0000F00Dull,
                   "no exec pending: frame rsp left unmodified");
    TEST_ASSERT_EQ(t->exec_pending, 0,
                   "no exec pending: flag still clear after the call");
}

/* Test: a task that has never exec'd carries no parked exec stack.
 *
 * task_exec parks the kernel stack it supersedes in stack_pending_free and
 * drains it at the next exec or at reap. A recycled task slot that inherited a
 * stale value here would double-free on its first exec, so "clear until an exec
 * puts something there" is the invariant worth pinning. PID 0 is the test
 * runner itself and has never been exec'd. */
static void test_exec_stack_pending_free_clear(void)
{
    struct task *t = task_get_by_pid(0);

    if (!t) {
        TEST_SKIP("task_get_by_pid(0) returned NULL");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)t->stack_pending_free, 0,
                   "PID 0 (never exec'd) has no parked exec stack");
}

/* Test: kernel stacks are never shared, and a parked exec stack never aliases
 * a live one.
 *
 * stack_pending_free holds the stack task_exec REPLACED; stack_base holds the
 * one it installed. If those ever named the same allocation, the drain at the
 * next exec would free the stack the task is running on and reap would free it
 * again. The same argument applies ACROSS tasks: two tasks sharing a kernel
 * stack, or one task's parked stack matching another's live stack, is the same
 * double-free with an extra step.
 *
 * Both fields are written together inside one interrupt-disabled publication
 * block, so the property holds at every instant and is checkable live. The
 * cross-task walk always has subjects (the test runner itself is a live task
 * with a stack), so this cannot pass vacuously. */
static void test_exec_stack_pointers_never_alias(void)
{
    uint32_t a, b;
    uint32_t live = 0;

    for (a = 0; a < TASK_MAX; a++) {
        struct task *ta = task_get_by_pid(a);
        if (!ta || !ta->stack_base)
            continue;
        live++;

        /* Within one task: the parked stack is never the live one. */
        if (ta->stack_pending_free)
            TEST_ASSERT(ta->stack_pending_free != ta->stack_base,
                        "parked exec stack never aliases its own live stack");

        for (b = a + 1; b < TASK_MAX; b++) {
            struct task *tb = task_get_by_pid(b);
            if (!tb || !tb->stack_base)
                continue;
            TEST_ASSERT(ta->stack_base != tb->stack_base,
                        "no two tasks share a kernel stack");
            if (ta->stack_pending_free)
                TEST_ASSERT(ta->stack_pending_free != tb->stack_base,
                            "a parked stack is never another task's live stack");
            if (tb->stack_pending_free)
                TEST_ASSERT(tb->stack_pending_free != ta->stack_base,
                            "a parked stack is never another task's live stack");
            if (ta->stack_pending_free && tb->stack_pending_free)
                TEST_ASSERT(ta->stack_pending_free != tb->stack_pending_free,
                            "two tasks never park the same stack");
        }
    }

    /* Proves the live-live comparison had subjects. It does NOT prove the
     * parked-stack comparisons ran: in steady state stack_pending_free is
     * already drained, so those branches are usually skipped. Observing a
     * parked stack requires driving a real exec, which a kernel unit test
     * cannot do -- a post-commit failure terminates the calling task by design
     * and the test runner IS a task. That coverage is owned by the
     * fault-injected exec-lifecycle item in the process-model-extensions
     * roadmap (exec commit point / kernel-stack reclamation). */
    TEST_ASSERT(live > 0, "task table has at least one task with a kernel stack");
}

/* Test: the exec kernel-stack reclamation rule returns every frame.
 *
 * The leak this section closes was arithmetic: task_exec allocates
 * TASK_STACK_SIZE/4096 + 1 frames (the +1 is the guard page BELOW the stack)
 * and reap freed only the latest such allocation, so each re-exec lost that
 * many frames permanently. This exercises the allocate/guard/free rule
 * task_free_kernel_stack() implements -- same page count, same
 * uninstall-guard-before-PMM-free order -- and asserts the free-frame count
 * comes back to exactly where it started. A missing uninstall or an off-by-one
 * page count shows up here as a non-zero delta.
 *
 * TEST-SIDE-EFFECT-ALLOWED: installs and then uninstalls one guard page on a
 * frame this test itself owns for the duration. Paired and self-contained --
 * no task, no boot infrastructure, and no state survives the test. */
static void test_exec_kernel_stack_reclaim_leak_free(void)
{
    uint32_t pages = TASK_STACK_SIZE / 4096u;   /* usable; kstack adds the guard */
    uint64_t before, after;
    uintptr_t lo;

    /* Warm-up cycle: the first guard in a direct-map region splits its huge
     * page, and the page-table frame that split takes is kept by design (the
     * split is never undone). Measure only a cycle that reuses the split. */
    lo = kstack_alloc(pages, "GUARD: test exec stack reclaim");
    if (!lo) {
        TEST_SKIP("kstack_alloc for a task-stack-sized block failed");
        return;
    }
    task_test_free_kernel_stack((uint8_t *)lo);

    before = pmm_get_free_frames();
    lo = kstack_alloc(pages, "GUARD: test exec stack reclaim");
    if (!lo) {
        TEST_SKIP("kstack_alloc for a task-stack-sized block failed");
        return;
    }
    TEST_ASSERT_EQ(pmm_get_free_frames(), before - (pages + 1u),
                   "allocating a task kernel stack consumes stack+guard frames");

    /* Hand it to the PRODUCTION helper, exactly as task_exec and task_cleanup
     * do. Calling the real function is the point: a test that re-implemented
     * the arithmetic would stay green while the helper drifted. */
    task_test_free_kernel_stack((uint8_t *)lo);

    after = pmm_get_free_frames();
    TEST_ASSERT_EQ(after, before,
                   "reclaiming a task kernel stack returns every frame");
}

/* ---- task_exec staging-buffer ownership token ---------------------------
 *
 * The token is what lets task_exec release the caller's staging buffer BEFORE
 * publication (once published, a tick can carry the task into the new image and
 * the caller never runs again). Both task_exec and the caller invoke the
 * release unconditionally, so the whole design rests on it running EXACTLY
 * once. These tests pin that directly rather than inferring it from an exec. */

static uint32_t s_staging_release_calls;

static void test_staging_counting_release(struct task_exec_staging *st)
{
    s_staging_release_calls++;
    if (st)
        st->ptr = (void *)0;
}

/* Test: the release runs exactly once no matter how many times it is invoked.
 * This is the double-free guard -- task_exec releases on the success path and
 * the caller releases again after the call, and only one of them may free. */
static void test_exec_staging_release_is_idempotent(void)
{
    struct task_exec_staging st;
    uint8_t dummy = 0;

    s_staging_release_calls = 0;
    st.release = test_staging_counting_release;
    st.ptr = &dummy;
    st.phys = 0;
    st.pages = 0;

    task_exec_staging_release(&st);
    TEST_ASSERT_EQ((uint64_t)s_staging_release_calls, 1,
                   "first staging release invokes the hook exactly once");

    /* The caller's post-call release, and then a paranoid third: both no-ops. */
    task_exec_staging_release(&st);
    task_exec_staging_release(&st);
    TEST_ASSERT_EQ((uint64_t)s_staging_release_calls, 1,
                   "repeat staging releases are no-ops (no double free)");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)st.release, 0,
                   "a consumed staging token clears its release hook");
}

/* Test: a token with nothing owed, and a NULL token, are both safe no-ops --
 * the shape a caller with a borrowed or static buffer passes. */
static void test_exec_staging_release_empty_is_safe(void)
{
    struct task_exec_staging st;

    s_staging_release_calls = 0;
    st.release = (task_exec_release_fn)0;
    st.ptr = (void *)0;
    st.phys = 0;
    st.pages = 0;

    task_exec_staging_release(&st);
    task_exec_staging_release((struct task_exec_staging *)0);
    TEST_ASSERT_EQ((uint64_t)s_staging_release_calls, 0,
                   "empty and NULL staging tokens release nothing");
}

/* Test: the shared kmalloc release hook actually RETURNS the allocation, not
 * merely clears the bookkeeping. Uses the PRODUCTION hook the three
 * kmalloc-shaped callers pass to task_exec.
 *
 * The heap-accounting assertion is the load-bearing one: asserting only that
 * ptr and release were cleared would stay green if the kfree were deleted and
 * the pointer nulled anyway, which is a leak that looks exactly like success. */
static void test_exec_staging_kfree_shape(void)
{
    struct task_exec_staging st;
    uint64_t before, after;
    void *p;

    before = heap_get_free();
    p = kmalloc(64);
    if (!p) {
        TEST_SKIP("kmalloc(64) failed");
        return;
    }
    TEST_ASSERT(heap_get_free() < before,
                "kmalloc consumed heap capacity (baseline is measurable)");

    st.release = task_exec_staging_kfree;
    st.ptr = p;
    st.phys = 0;
    st.pages = 0;

    task_exec_staging_release(&st);
    after = heap_get_free();

    TEST_ASSERT_EQ(after, before,
                   "kmalloc staging release returns the allocation to the heap");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)st.ptr, 0,
                   "kmalloc staging release clears the buffer pointer");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)st.release, 0,
                   "kmalloc staging release consumes the token");
}

/* Test: per-thread kernel_rsp mirrors task-level kernel_rsp for thread 0.
 * PID 0 uses the boot stack (both values are 0).
 * PID > 0 tasks created by task_create have a non-zero kernel_rsp. */
static void test_per_thread_kernel_rsp_mirror(void)
{
    struct task *t0 = task_get_by_pid(0);
    if (!t0) {
        TEST_SKIP("task_get_by_pid(0) returned NULL");
        return;
    }
    TEST_ASSERT_EQ(t0->threads[0].kernel_rsp, t0->kernel_rsp,
                   "PID 0 threads[0].kernel_rsp mirrors task kernel_rsp");

    /* Check a non-PID-0 task if one exists (DPC worker, work queue, etc.) */
    struct task *t1 = task_get_by_pid(1);
    if (t1 && t1->state != TASK_DEAD) {
        TEST_ASSERT_EQ(t1->threads[0].kernel_rsp, t1->kernel_rsp,
                       "PID 1 threads[0].kernel_rsp mirrors task");
        TEST_ASSERT(t1->kernel_rsp != 0,
                    "PID 1 kernel_rsp is non-zero (allocated stack)");
    }
}

/* Regression test for cooperative-yield fairness (fixed 2026-04-15).
 *
 * The bug: find_next_task() iterated tasks starting at from_task+1 and
 * tied same-priority candidates with strict '>'. When the caller
 * cooperatively yielded (RUNNING, not BLOCKED), the scheduler always
 * picked a thread in another task before reaching same-task siblings,
 * so a freshly-created kthread starved indefinitely. Symptom: ALPC
 * handshake tests timed out 5s waiting for a worker that never ran.
 *
 * This test is the canonical positive contract: a `while (!cond) yield()`
 * loop MUST be able to wait for a sibling kthread without thread_join. */
static volatile int g_yield_worker_ran = 0;

static void yield_fairness_worker(void *arg)
{
    (void)arg;
    g_yield_worker_ran = 1;
}

static void test_sched_cooperative_yield_fairness(void)
{
    g_yield_worker_ran = 0;
    int tid = kthread_create(yield_fairness_worker, NULL, 0);
    TEST_ASSERT(tid >= 0, "kthread_create succeeds");
    if (tid < 0)
        return;

    /* Bounded yield loop: 100k iterations is several orders of magnitude
     * more than needed if the scheduler is fair. If the worker never
     * runs, this exits with the assertion below catching it -- never
     * an infinite hang. */
    int i;
    for (i = 0; i < 100000 && !g_yield_worker_ran; i++)
        thread_yield();

    TEST_ASSERT(g_yield_worker_ran,
                "sibling kthread runs while caller cooperatively yields");

    /* Reap the worker so the thread slot is freed cleanly. */
    thread_join((uint32_t)tid);
}

static volatile int s_changer_step;

static void test_thread_changer(void *arg)
{
    int i;

    (void)arg;
    thread_change_begin();
    s_changer_step = 1;
    for (i = 0; i < 20; i++)
        yield();
    s_changer_step = 2;
    thread_change_end();
}

/* A thread is not made, nor one ended, while another is being made, even by a
 * thread more urgent than its maker. */
static void test_sched_one_thread_maker(void)
{
    struct task *t = task_current();
    uint32_t self = thread_current()->id;
    uint32_t prio = thread_current()->base_priority;
    int end;

    for (end = 0; end < 2; end++) {
        int worker, made, i;

        s_changer_step = 0;
        worker = kthread_create(test_thread_changer, NULL, 0);
        TEST_ASSERT(worker > 0, "a maker starts");
        for (i = 0; i < 1000 && s_changer_step == 0; i++)
            yield();
        thread_set_priority(t->pid, self, THREAD_PRIO_REALTIME);
        if (end)
            made = ssdt_dispatch(SSDT_NtTerminateThread, (uint64_t)worker, 0, 0, 0, 0, 0) == STATUS_SUCCESS;
        else
            made = kthread_create(test_thread_entry, NULL, 0);
        thread_set_priority(t->pid, self, prio);
        TEST_ASSERT(made > 0, "it is done");
        TEST_ASSERT_EQ(s_changer_step, 2, "after the maker is");
        if (!end)
            thread_join((uint32_t)made);
        thread_join((uint32_t)worker);
    }
}

/* A thread made suspended has not run before it is resumed. */
static void test_sched_created_suspended(void)
{
    uint64_t words[SSDT_ARGC_MAX] = {0};
    HANDLE h = 0;
    uint32_t tid, threads, mode;
    UNICODE_STRING name = {0};
    OBJECT_ATTRIBUTES oa = { .Length = sizeof(oa), .ObjectName = &name };
    NTSTATUS st;
    int i;

    g_thread_ran = 0;
    words[0] = (uint64_t)(uintptr_t)&h;
    words[3] = (uint64_t)-1;                          /* this process */
    words[4] = (uint64_t)(uintptr_t)test_thread_entry;
    words[6] = 0x41;                                  /* suspended, and a flag there is not */
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_NOT_SUPPORTED, "an unknown flag");
    words[6] = 1;                                     /* suspended */
    words[8] = 1ULL << 32;
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_INVALID_PARAMETER, "a 4 GiB stack");
    words[8] = THREAD_STACK_SIZE;
    words[9] = 1ULL << 20;
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_NOT_SUPPORTED, "a stack that grows");
    words[8] = words[9] = 2 * THREAD_STACK_SIZE;
    words[7] = 12;
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_NOT_SUPPORTED, "a place for it");
    words[7] = 0;
    words[2] = (uint64_t)(uintptr_t)&oa;
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_NOT_SUPPORTED, "a name");
    words[2] = 0;
    words[3] = 1;
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_NOT_SUPPORTED, "another process");
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtCreateThread, (uint64_t)(uintptr_t)&h, 0, 1, words[4], 0, 1),
                   STATUS_NOT_SUPPORTED, "nor by the older call");
    words[3] = (uint64_t)-1;
    threads = task_current()->num_threads;
    mode = ssdt_previous_mode();
    ssdt_set_previous_mode(SSDT_USER_MODE);           /* whose handle cannot go in the kernel */
    st = ssdt_dispatch_words(SSDT_NtCreateThreadEx, words);
    ssdt_set_previous_mode(mode);
    TEST_ASSERT_EQ(st, STATUS_ACCESS_VIOLATION, "nowhere for the handle");
    TEST_ASSERT_EQ(task_current()->num_threads, threads, "so no thread is made");
    TEST_ASSERT_EQ(ssdt_dispatch_words(SSDT_NtCreateThreadEx, words), STATUS_SUCCESS, "created suspended");
    {
        struct task *owner = (struct task *)0;
        struct thread *cthr = nt_resolve_thread_handle(h, &owner);
        TEST_ASSERT(cthr != (struct thread *)0 && owner == task_current(),
                    "NtCreateThreadEx returned valid tagged handle");
        if (!cthr || cthr->id == 0 || cthr->id >= THREAD_MAX)
            return;
        tid = cthr->id;
    }
    for (i = 0; i < 20; i++)
        yield();
    TEST_ASSERT_EQ(g_thread_ran, 0, "it has not run");
    TEST_ASSERT_EQ(task_current()->threads[tid].stack_size, 2 * THREAD_STACK_SIZE, "it has the stack asked for");
    TEST_ASSERT_EQ(task_current()->threads[tid].suspend_count, 1u, "it is suspended once");
    task_current()->threads[tid].suspend_count = 126;
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtSuspendThread, (uint64_t)h, (uint64_t)(uintptr_t)&mode, 0, 0, 0, 0),
                   STATUS_SUCCESS, "the last suspension there is");
    TEST_ASSERT_EQ(mode, 126u, "one more than before");
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtSuspendThread, (uint64_t)h, 0, 0, 0, 0, 0), STATUS_SUSPEND_COUNT_EXCEEDED,
                   "and no more");
    TEST_ASSERT_EQ(task_current()->threads[tid].suspend_count, 127u, "nor is it counted");
    task_current()->threads[tid].suspend_count = 1;
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtResumeThread, (uint64_t)h, 0, 0, 0, 0, 0), STATUS_SUCCESS, "resumed");
    thread_join(tid);
    TEST_ASSERT_EQ(g_thread_ran, 1, "now it has");
}

static void test_sched_kthread_slot_reuse(void)
{
    int i, fail_count = 0;

    g_thread_ran = 0;
    for (i = 0; i < THREAD_MAX + 4; i++) {
        int tid = kthread_create(test_thread_entry, NULL, 0);
        if (tid < 0) {
            fail_count++;
            break;
        }
        thread_join((uint32_t)tid);
    }
    /* One assertion covers all iterations -- avoids 20+ identical
     * [ OK ] lines on the serial log. */
    TEST_ASSERT_EQ(fail_count, 0,
                   "joined kthread slot reused past THREAD_MAX without failure");
}

/* ---------------------------------------------------------------------------
 * Deterministic race-barrier tests -- see include/kernel/test/race_barrier.h.
 *
 * Two kthreads (A and B) reach a test_race_barrier_t and park on their
 * release events. The main test thread calls release(a_first) to choose
 * which worker runs its post-barrier branch first, then observes a
 * "winner" integer written by the awakened thread. Repeating the
 * rendezvous 100 times per direction catches scheduler drift that might
 * let the nominally-second thread sneak ahead on a lucky tick.
 * ------------------------------------------------------------------------- */

static test_race_barrier_t g_race_barrier;
/* Order-of-post-checkpoint log: first worker to write becomes winner=1
 * or winner=2. Written with simple volatile assignments; no atomics
 * needed because the release() -> yield -> release() sequence serialises
 * the two writes by construction. */
static volatile int g_race_barrier_winner;
static volatile int g_race_barrier_a_ran;
static volatile int g_race_barrier_b_ran;

static void race_barrier_worker_a(void *arg)
{
    (void)arg;
    test_race_barrier_arrive_a(&g_race_barrier);
    /* First worker to reach this line records the ordering. */
    if (g_race_barrier_winner == 0)
        g_race_barrier_winner = 1;
    g_race_barrier_a_ran = 1;
}

static void race_barrier_worker_b(void *arg)
{
    (void)arg;
    test_race_barrier_arrive_b(&g_race_barrier);
    if (g_race_barrier_winner == 0)
        g_race_barrier_winner = 2;
    g_race_barrier_b_ran = 1;
}

/* Run one rendezvous with the given release order. Returns 1 if the
 * observed winner matches the requested order, 0 if the ordering missed,
 * -1 on a setup failure (kthread_create shortage, worker never ran).
 *
 * Partial-create cleanup: if A creates but B fails, A is already parked
 * inside arrive_a() waiting on a_reached. We MUST signal a_reached
 * before joining A, otherwise thread_join hangs waiting on a worker
 * that has no path forward. Symmetric handling is unnecessary because
 * B is only created after A succeeded -- if B fails, A exists; if A
 * fails, we return immediately without creating B. */
static int race_barrier_run_once(int a_first)
{
    test_race_barrier_init(&g_race_barrier);
    g_race_barrier_winner = 0;
    g_race_barrier_a_ran = 0;
    g_race_barrier_b_ran = 0;

    int ta = kthread_create(race_barrier_worker_a, NULL, 0);
    if (ta < 0)
        return -1;

    int tb = kthread_create(race_barrier_worker_b, NULL, 0);
    if (tb < 0) {
        /* A is already parked inside arrive_a(). Unblock it so
         * thread_join() can reap the slot instead of deadlocking. */
        event_set(&g_race_barrier.a_reached);
        thread_join((uint32_t)ta);
        return -1;
    }

    test_race_barrier_release(&g_race_barrier, a_first);

    /* If release() timed out waiting for arrivals, both workers were
     * unconditionally signalled so join() won't deadlock -- but this
     * rendezvous is a failed setup, not a valid ordering check. */
    if (g_race_barrier.release_timed_out) {
        thread_join((uint32_t)ta);
        thread_join((uint32_t)tb);
        return -1;
    }

    thread_join((uint32_t)ta);
    thread_join((uint32_t)tb);

    if (!g_race_barrier_a_ran || !g_race_barrier_b_ran)
        return -1;

    int expected_winner = a_first ? 1 : 2;
    return g_race_barrier_winner == expected_winner;
}

/* The iteration loops accumulate counts and assert ONCE at the end.
 * Asserting per-iteration emits 100 identical [ OK ] lines on the
 * serial log per test -- noise that obscures real signal. The final
 * assertions still surface any failure via the exact count. */
static void test_sched_race_barrier_a_first(void)
{
    int hits = 0, setup_fail = 0;
    const int iterations = 100;
    int i;
    for (i = 0; i < iterations; i++) {
        int r = race_barrier_run_once(/*a_first=*/1);
        if (r < 0) setup_fail++;
        else if (r == 1) hits++;
    }
    TEST_ASSERT_EQ(setup_fail, 0,
                   "race_barrier_run_once succeeded every iteration (a_first=1)");
    TEST_ASSERT_EQ(hits, iterations,
                   "release(a_first=1) wakes A first on every iteration");
}

static void test_sched_race_barrier_b_first(void)
{
    int hits = 0, setup_fail = 0;
    const int iterations = 100;
    int i;
    for (i = 0; i < iterations; i++) {
        int r = race_barrier_run_once(/*a_first=*/0);
        if (r < 0) setup_fail++;
        else if (r == 1) hits++;
    }
    TEST_ASSERT_EQ(setup_fail, 0,
                   "race_barrier_run_once succeeded every iteration (a_first=0)");
    TEST_ASSERT_EQ(hits, iterations,
                   "release(a_first=0) wakes B first on every iteration");
}

/* Sanity check: barrier init leaves both arrival flags clear and both
 * events unsignalled so a second rendezvous on the same barrier starts
 * from a known-good state. Exercises init() in isolation. */
static void test_sched_race_barrier_init_clears_state(void)
{
    test_race_barrier_init(&g_race_barrier);
    TEST_ASSERT_EQ(g_race_barrier.a_arrived, 0,
                   "init clears a_arrived");
    TEST_ASSERT_EQ(g_race_barrier.b_arrived, 0,
                   "init clears b_arrived");
    TEST_ASSERT_EQ(g_race_barrier.release_timed_out, 0,
                   "init clears release_timed_out");
    TEST_ASSERT_EQ(event_is_set(&g_race_barrier.a_reached), 0,
                   "init leaves a_reached unsignalled");
    TEST_ASSERT_EQ(event_is_set(&g_race_barrier.b_reached), 0,
                   "init leaves b_reached unsignalled");
}

/* Test: irql_to_tpr maps every IRQL band to the correct LAPIC TPR byte. */
static void test_irql_to_tpr_mapping(void)
{
    TEST_ASSERT_EQ(irql_to_tpr(PASSIVE_LEVEL), 0x00u, "PASSIVE -> TPR 0x00");
    TEST_ASSERT_EQ(irql_to_tpr(APC_LEVEL), 0x00u, "APC -> TPR 0x00");
    TEST_ASSERT_EQ(irql_to_tpr(DISPATCH_LEVEL), 0x20u, "DISPATCH -> TPR 0x20");
    TEST_ASSERT_EQ(irql_to_tpr(DIRQL_MIN), 0x20u, "DIRQL 3 -> TPR (3-1)<<4");
    TEST_ASSERT_EQ(irql_to_tpr((KIRQL)5), 0x40u, "DIRQL 5 -> TPR 0x40");
    TEST_ASSERT_EQ(irql_to_tpr(DIRQL_MAX), 0xD0u, "DIRQL 14 -> TPR 0xD0");
    TEST_ASSERT_EQ(irql_to_tpr(CLOCK_LEVEL), 0xFFu, "CLOCK -> TPR 0xFF");
    TEST_ASSERT_EQ(irql_to_tpr(HIGH_LEVEL), 0xFFu, "HIGH -> TPR 0xFF");
}

/* Test: the redundant-TPR-write skip (KeRaiseIrql/KeLowerIrql) relies on
 * adjacent IRQLs sharing a TPR class. Pin those collapses so the skip stays
 * correct if the TPR mapping is ever changed. */
static void test_irql_tpr_skip_invariant(void)
{
    TEST_ASSERT_EQ(irql_to_tpr(PASSIVE_LEVEL), irql_to_tpr(APC_LEVEL),
                   "PASSIVE and APC must share a TPR (skip precondition)");
    TEST_ASSERT_EQ(irql_to_tpr(CLOCK_LEVEL), irql_to_tpr(HIGH_LEVEL),
                   "CLOCK and HIGH must share TPR 0xFF");
    TEST_ASSERT_EQ(irql_to_tpr(IPI_LEVEL), irql_to_tpr(HIGH_LEVEL),
                   "IPI and HIGH must share TPR 0xFF");
}

/* Test: vector_to_irql maps hardware vectors to the right IRQL at every band
 * boundary (exception / ISA / device DIRQL / system). */
static void test_vector_to_irql_boundaries(void)
{
    TEST_ASSERT_EQ(vector_to_irql(0x1F), PASSIVE_LEVEL, "exception 0x1F -> PASSIVE");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_PIT_TIMER), CLOCK_LEVEL, "PIT -> CLOCK");
    TEST_ASSERT_EQ(vector_to_irql(0x21), DISPATCH_LEVEL, "ISA 0x21 -> DISPATCH");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_LAPIC_TIMER), CLOCK_LEVEL, "LAPIC timer -> CLOCK");
    TEST_ASSERT_EQ(vector_to_irql(0x2F), DISPATCH_LEVEL, "ISA 0x2F -> DISPATCH");
    TEST_ASSERT_EQ(vector_to_irql(0x30), DIRQL_MIN, "device 0x30 -> DIRQL 3");
    TEST_ASSERT_EQ(vector_to_irql(0xEF), DIRQL_MAX, "device 0xEF -> DIRQL 14");
    TEST_ASSERT_EQ(vector_to_irql(0xF0), HIGH_LEVEL, "system 0xF0 -> HIGH");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_WAKE), IPI_LEVEL, "wake IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_RENDEZVOUS), IPI_LEVEL, "rendezvous IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_LAPIC_ERROR), HIGH_LEVEL, "LAPIC error -> HIGH");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_CR_VERIFY), IPI_LEVEL, "CR verify IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_ASYNC_INIT), IPI_LEVEL, "async init IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_RESCHEDULE), IPI_LEVEL, "reschedule IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(VECTOR_IPI_TLB_SHOOTDOWN), IPI_LEVEL, "TLB IPI -> IPI");
    TEST_ASSERT_EQ(vector_to_irql(0xFF), HIGH_LEVEL, "spurious 0xFF -> HIGH");
}

/* ---- event_t wait queue ---- */

/* The fixtures mark the running thread blocked, so they stay inside an IRQ-off
 * window (no tick can schedule it away) and restore it before leaving. */
static void test_event_prepare_block_recheck(void)
{
    event_t ev;
    struct thread *thr = thread_current();
    uint32_t saved_state, state_signalled, state_queued, waiters_signalled;
    uint32_t waiters_once, waiters_twice;
    struct event *saved_on;
    int r_signalled, r_once, r_twice;
    uint64_t flags;

    TEST_ASSERT(thr != (struct thread *)0, "test runs on a thread");
    event_init(&ev, "test_prepare", EVENT_AUTO_RESET, 0);

    flags = local_irq_save();
    saved_state = thr->state;
    saved_on = thr->event_blocked_on;

    /* A signal that landed after event_wait's check must stop the block. */
    atomic_set(&ev.state, 1);
    r_signalled = event_prepare_block(&ev);
    state_signalled = thr->state;
    waiters_signalled = ev.num_waiters;

    atomic_set(&ev.state, 0);
    r_once = event_prepare_block(&ev);
    state_queued = thr->state;
    waiters_once = ev.num_waiters;
    r_twice = event_prepare_block(&ev);
    waiters_twice = ev.num_waiters;

    thr->event_blocked_on = saved_on;
    thr->state = saved_state;
    local_irq_restore(flags);

    TEST_ASSERT_EQ(r_signalled, EVENT_BLOCK_SIGNALLED, "set event does not block");
    TEST_ASSERT_EQ(state_signalled, saved_state, "set event leaves the thread runnable");
    TEST_ASSERT_EQ(waiters_signalled, 0u, "set event does not queue");
    TEST_ASSERT_EQ(r_once, EVENT_BLOCK_QUEUED, "clear event queues");
    TEST_ASSERT_EQ(state_queued, (uint32_t)THREAD_BLOCKED, "clear event blocks");
    TEST_ASSERT_EQ(waiters_once, 1u, "one queue entry");
    TEST_ASSERT_EQ(r_twice, EVENT_BLOCK_QUEUED, "retry still blocks");
    TEST_ASSERT_EQ(waiters_twice, 1u, "retry reuses its entry");
}

/* A full queue must leave the thread runnable: blocked with no entry, nothing
 * could ever wake it. */
static void test_event_prepare_block_full_queue(void)
{
    event_t ev;
    struct thread *thr = thread_current();
    uint32_t saved_state, state_after;
    int r;
    uint64_t flags;

    TEST_ASSERT(thr != (struct thread *)0, "test runs on a thread");
    event_init(&ev, "test_full", EVENT_MANUAL_RESET, 0);
    for (uint32_t i = 0; i < EVENT_MAX_WAITERS; i++) {
        ev.waiter_tasks[i] = 0xFFFFFFF0u;   /* no such task */
        ev.waiter_threads[i] = i;
    }
    ev.num_waiters = EVENT_MAX_WAITERS;

    flags = local_irq_save();
    saved_state = thr->state;
    r = event_prepare_block(&ev);
    state_after = thr->state;
    thr->state = saved_state;
    local_irq_restore(flags);

    TEST_ASSERT_EQ(r, EVENT_BLOCK_NO_SLOT, "full queue reports no slot");
    TEST_ASSERT_EQ(state_after, saved_state, "full queue leaves the thread runnable");
    TEST_ASSERT_EQ(ev.num_waiters, (uint32_t)EVENT_MAX_WAITERS, "full queue unchanged");
}

/* Auto-reset: stale entries ahead of a blocked waiter must not take the wake, and
 * blocked is not enough to be live: a thread blocked on another event is stale. */
static void test_event_auto_set_skips_stale(void)
{
    event_t ev, other;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    uint32_t saved_state, state_elsewhere, state_here, waiters_after;
    struct event *saved_on;
    uint64_t flags;

    TEST_ASSERT(thr != (struct thread *)0, "test runs on a thread");
    event_init(&other, "test_other", EVENT_AUTO_RESET, 0);
    event_init(&ev, "test_stale", EVENT_AUTO_RESET, 0);

    flags = local_irq_save();
    saved_state = thr->state;
    saved_on = thr->event_blocked_on;

    ev.waiter_tasks[0] = cur->pid;
    ev.waiter_threads[0] = thr->id;
    ev.num_waiters = 1;
    thr->event_blocked_on = &other;
    thr->state = THREAD_BLOCKED;
    event_set(&ev);
    state_elsewhere = thr->state;

    atomic_set(&ev.state, 0);
    ev.waiter_tasks[0] = 0xFFFFFFF0u;       /* no such task */
    ev.waiter_threads[0] = 0;
    ev.waiter_tasks[1] = cur->pid;
    ev.waiter_threads[1] = thr->id;
    ev.waiter_tasks[2] = 0xFFFFFFF1u;       /* later entry stays queued */
    ev.waiter_threads[2] = 0;
    ev.num_waiters = 3;
    thr->event_blocked_on = &ev;
    thr->state = THREAD_BLOCKED;
    event_set(&ev);
    state_here = thr->state;
    waiters_after = ev.num_waiters;

    thr->event_blocked_on = saved_on;
    thr->state = saved_state;
    local_irq_restore(flags);

    TEST_ASSERT_EQ(state_elsewhere, (uint32_t)THREAD_BLOCKED,
                   "thread blocked on another event is not woken");
    TEST_ASSERT_EQ(state_here, (uint32_t)THREAD_READY, "blocked waiter gets the wake");
    TEST_ASSERT_EQ(waiters_after, 1u, "stale head and woken entry both left");
    TEST_ASSERT_EQ(ev.waiter_tasks[0], 0xFFFFFFF1u, "later entry moved to the head");
}

/* A consumer on another CPU may free the event as soon as it returns, so it must
 * not return while a setter still holds the event lock. The test plays the setter
 * mid-event_set: state published, lock held. */
static event_t           s_settle_ev;
static volatile uint32_t s_settle_done;

static void settle_consumer_dpc(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    (void)event_try_consume(&s_settle_ev);
    __atomic_store_n(&s_settle_done, 1, __ATOMIC_RELEASE);
}

static void test_event_consume_waits_for_setter(void)
{
    KDPC dpc;
    uint32_t me = smp_this_cpu()->cpu_id, slot;
    uint32_t spins, done_under_lock;
    uint64_t flags;

    for (slot = 1; slot < MAX_CPUS; slot++) {
        if (slot != me && smp_cpu_is_online(slot))
            break;
    }
    if (slot == MAX_CPUS) {
        TEST_SKIP("no second online CPU to target");
        return;
    }

    event_init(&s_settle_ev, "test_settle", EVENT_AUTO_RESET, 0);
    s_settle_done = 0;
    KeInitializeDpc(&dpc, settle_consumer_dpc, (void *)0);
    KeSetTargetProcessorDpc(&dpc, (uint8_t)slot);

    spin_lock_irqsave(&s_settle_ev.lock, &flags);
    atomic_set(&s_settle_ev.state, 1);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    /* Long enough for the AP to reach the state, which its CAS then consumes. */
    for (spins = 0; atomic_read(&s_settle_ev.state) && spins < EVENT_SETTLE_SPINS; spins++)
        __asm__ volatile("pause");
    for (spins = 0; spins < EVENT_SETTLE_SPINS / 100u; spins++)
        __asm__ volatile("pause");
    done_under_lock = __atomic_load_n(&s_settle_done, __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(&s_settle_ev.lock, flags);

    for (spins = 0; !__atomic_load_n(&s_settle_done, __ATOMIC_ACQUIRE) &&
                    spins < EVENT_SETTLE_SPINS; spins++)
        __asm__ volatile("pause");

    TEST_ASSERT_EQ(atomic_read(&s_settle_ev.state), 0, "AP consumed the signal");
    TEST_ASSERT_EQ(done_under_lock, 0u, "consumer waits while the setter holds the lock");
    TEST_ASSERT_EQ(s_settle_done, 1u, "consumer returns once the setter is done");
    KeFlushQueuedDpcs();
}

/* The idle threaded-DPC worker blocks instead of polling. */
static void test_dpc_worker_blocks_when_idle(void)
{
    extern struct task *dpc_worker_task_for_test(void);
    struct task *worker;
    uint64_t start = system_get_ticks();
    uint32_t state = (uint32_t)THREAD_READY;

    dpc_start_threads();
    while (!(worker = dpc_worker_task_for_test()) &&
           system_get_ticks() - start < DPC_WORKER_BLOCK_WAIT_TICKS)
        yield();
    TEST_ASSERT(worker != (struct task *)0, "worker has started");

    start = system_get_ticks();
    while (system_get_ticks() - start < DPC_WORKER_BLOCK_WAIT_TICKS) {
        state = __atomic_load_n(&worker->threads[0].state, __ATOMIC_ACQUIRE);
        if (state == (uint32_t)THREAD_BLOCKED)
            break;
        yield();
    }
    TEST_ASSERT_EQ(state, (uint32_t)THREAD_BLOCKED, "idle worker is blocked");
}

/* ---- DPC object + per-CPU queue tests ---- */

static void dpc_noop_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
}

/* Test: KeInitializeDpc sets all KDPC fields to documented defaults. */
static void test_dpc_init_fields(void)
{
    KDPC dpc;
    KeInitializeDpc(&dpc, dpc_noop_routine, (void *)0x1234);
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)dpc.routine,
                   (uint64_t)(uintptr_t)dpc_noop_routine, "routine stored");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)dpc.deferred_ctx, 0x1234u, "context stored");
    TEST_ASSERT_EQ((uint64_t)dpc.queued, 0u, "not queued initially");
    TEST_ASSERT_EQ((uint64_t)dpc.cpu_target, (uint64_t)DPC_TARGET_CURRENT,
                   "target defaults to current CPU");
    TEST_ASSERT_EQ((uint64_t)dpc.importance, (uint64_t)MediumImportance,
                   "default importance is Medium");
    TEST_ASSERT_EQ((uint64_t)dpc.threaded, 0u, "not threaded by default");
}

/* Test: KeInitializeThreadedDpc sets threaded=1 and otherwise matches the
 * KeInitializeDpc field defaults. */
static void test_dpc_init_threaded(void)
{
    KDPC dpc;
    KeInitializeThreadedDpc(&dpc, dpc_noop_routine, (void *)0x55);
    TEST_ASSERT_EQ((uint64_t)dpc.threaded, 1u, "KeInitializeThreadedDpc sets threaded=1");
    TEST_ASSERT_EQ((uint64_t)dpc.queued, 0u, "threaded DPC not queued initially");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)dpc.deferred_ctx, 0x55u, "context stored");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)dpc.routine,
                   (uint64_t)(uintptr_t)dpc_noop_routine, "routine stored");
}

/* Test: dpc_start_threads brings up the all-CPU drain worker and is
 * CAS-idempotent (boot already started it; a second call must be a no-op). The
 * worker thread's stack is a permanent one-time allocation, not a leak -- and
 * is zero here when boot started it first, so TEST_LEAK_IGNORE only matters if
 * this test is the very first starter. */
static void test_dpc_worker_started(void)
{
    TEST_LEAK_IGNORE("threaded DPC worker is a permanent one-time global thread");
    dpc_start_threads();   /* idempotent: no-op if boot already started it */
    TEST_ASSERT_EQ((uint64_t)dpc_worker_started(), 1u,
                   "dpc_start_threads brings up the all-CPU drain worker");
}

/* Test: insert / re-insert / remove on the shared per-CPU DPC queue.
 *
 * Every observation goes through dpc_sample_queue(), which reads the depth
 * counter AND walks the linked contents in ONE DPC_QLOCK critical section.
 * That is what makes the assertions interference-proof: any CPU may insert
 * into this queue (dpc_insert_core lets a remote producer target CPU 0, which
 * is where this test runs) and raising local IRQL to HIGH_LEVEL stops only
 * THIS CPU's drain, so exact deltas between separately-read depth samples
 * verify nothing. Two things are checked instead, both consistent by
 * construction: depth == list_len inside each snapshot (the depth-bookkeeping
 * invariant), and the occurrence count of the NAMED KDPC on the list, which no
 * remote producer can disturb. dpc.queued / dpc.queued_cpu are read from the
 * KDPC directly -- the test owns that stack object exclusively, and those
 * fields belong to the owning queue's lock, not necessarily this CPU's. */
static void test_dpc_insert_remove(void)
{
    KDPC dpc;
    KIRQL old;
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    int r1, r2, rm1, rm2;
    int ok0, ok1, ok2, ok3;
    uint32_t qf1, qf2, qcpu;
    struct dpc_queue_sample s0 = {0, 0, 0, 0, 0}, s1 = {0, 0, 0, 0, 0};
    struct dpc_queue_sample s2 = {0, 0, 0, 0, 0}, s3 = {0, 0, 0, 0, 0};

    KeInitializeDpc(&dpc, dpc_noop_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    ok0  = dpc_sample_queue(my_cpu, &dpc, &s0);
    r1   = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    qf1  = dpc.queued;
    qcpu = dpc.queued_cpu;
    ok1  = dpc_sample_queue(my_cpu, &dpc, &s1);
    r2   = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    ok2  = dpc_sample_queue(my_cpu, &dpc, &s2);
    rm1  = KeRemoveQueueDpc(&dpc);
    qf2  = dpc.queued;
    ok3  = dpc_sample_queue(my_cpu, &dpc, &s3);
    rm2  = KeRemoveQueueDpc(&dpc);
    KeLowerIrql(old);

    /* A truncated walk counted fewer entries than the list holds, so its
     * list_len says nothing about depth. Truncation is its own assertion, and
     * because TEST_ASSERT_EQ RECORDS a failure and returns rather than aborting,
     * every depth comparison below is additionally guarded on !truncated -- a
     * legitimately deep ambient queue must not manufacture a depth-accounting
     * failure, which is the exact interference this section exists to remove. */
    TEST_ASSERT_EQ((uint64_t)ok0, 1u, "snapshot before insert taken");
    TEST_ASSERT_EQ((uint64_t)ok1, 1u, "snapshot after insert taken");
    TEST_ASSERT_EQ((uint64_t)ok2, 1u, "snapshot after re-insert taken");
    TEST_ASSERT_EQ((uint64_t)ok3, 1u, "snapshot after remove taken");
    TEST_ASSERT_EQ((uint64_t)s0.truncated, 0u, "snapshot 0 walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s1.truncated, 0u, "snapshot 1 walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s2.truncated, 0u, "snapshot 2 walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s3.truncated, 0u, "snapshot 3 walked the whole queue");

    /* Depth bookkeeping: counter and contents were read under one lock, so
     * this holds at every sample regardless of unrelated queue traffic. */
    TEST_ASSERT_EQ((uint64_t)(s0.truncated || s0.depth == s0.list_len), 1u,
                   "depth matches linked contents before insert");
    TEST_ASSERT_EQ((uint64_t)(s1.truncated || s1.depth == s1.list_len), 1u,
                   "depth matches linked contents after insert");
    TEST_ASSERT_EQ((uint64_t)(s2.truncated || s2.depth == s2.list_len), 1u,
                   "depth matches linked contents after re-insert");
    TEST_ASSERT_EQ((uint64_t)(s3.truncated || s3.depth == s3.list_len), 1u,
                   "depth matches linked contents after remove");

    /* Contract of the NAMED KDPC -- unperturbable by remote producers. */
    TEST_ASSERT_EQ((uint64_t)s0.occurrences, 0u, "not linked before insert");
    TEST_ASSERT_EQ((uint64_t)r1, 1u, "first insert returns 1 (newly queued)");
    TEST_ASSERT_EQ((uint64_t)qf1, 1u, "queued flag set");
    TEST_ASSERT_EQ((uint64_t)qcpu, (uint64_t)my_cpu, "queued_cpu bound to inserting CPU");
    TEST_ASSERT_EQ((uint64_t)s1.occurrences, 1u, "linked exactly once after insert");
    TEST_ASSERT_EQ((uint64_t)r2, 0u, "re-insert returns 0 (already queued)");
    TEST_ASSERT_EQ((uint64_t)s2.occurrences, 1u,
                   "still linked exactly once after re-insert (no double-enqueue)");
    TEST_ASSERT_EQ((uint64_t)rm1, 1u, "remove returns 1");
    TEST_ASSERT_EQ((uint64_t)qf2, 0u, "queued flag cleared");
    TEST_ASSERT_EQ((uint64_t)s3.occurrences, 0u, "unlinked after remove");
    TEST_ASSERT_EQ((uint64_t)rm2, 0u, "remove un-queued returns 0");
}

/* Bounded drain attempts in test_dpc_drain_depth_accounting(). One
 * KiDispatchDpc() runs at most DPC_BATCH_LIMIT callbacks, and unrelated
 * producers may have queued entries ahead of ours. */
#define DPC_DRAIN_TEST_ROUNDS  8

/* Test: the pop-side depth decrement is accounted for.
 *
 * The insert/remove test above never reaches drain_queue(), so on its own it
 * leaves the pop-side decrement unproven -- breaking it would strand q->depth
 * above the real queue length, suppressing deep idle and falsifying the
 * watchdog's depth reporting while every other DPC test still passed. Sampling
 * after a drain closes that: depth and the linked contents are read under one
 * lock, so depth == list_len is a direct check on the decrement at the pop.
 *
 * The PRE-drain snapshot is what stops this being vacuous. Without it, an
 * insert that silently failed would leave the named DPC absent and unqueued,
 * the ambient queue would still satisfy depth == list_len, and every assertion
 * would pass without the drain ever touching our KDPC. That snapshot is taken
 * at HIGH_LEVEL so a timer tick cannot drain the evidence away first. */
static void test_dpc_drain_depth_accounting(void)
{
    KDPC dpc;
    struct dpc_queue_sample sp = {0, 0, 0, 0, 0}, s = {0, 0, 0, 0, 0};
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    KIRQL old;
    int r, okp, ok = 0, rounds, leftover;
    uint32_t qp;

    KeInitializeDpc(&dpc, dpc_noop_routine, (void *)0);
    /* HighImportance HEAD-inserts (dpc_insert_core), so the fixture is the next
     * node the drain pops whatever the ambient queue holds. Tail-inserting it
     * made the test depend on ambient depth: one drain round runs at most
     * DPC_BATCH_LIMIT callbacks, so a legal queue deep enough would leave the
     * fixture behind the frontier and fail a test about depth accounting for a
     * reason that has nothing to do with depth accounting. */
    KeSetImportanceDpc(&dpc, HighImportance);

    KeRaiseIrql(HIGH_LEVEL, &old);
    r   = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    okp = dpc_sample_queue(my_cpu, &dpc, &sp);
    qp  = dpc.queued;
    KeLowerIrql(old);

    for (rounds = 0; rounds < DPC_DRAIN_TEST_ROUNDS; rounds++) {
        KiDispatchDpc();
        ok = dpc_sample_queue(my_cpu, &dpc, &s);
        if (ok && !s.truncated && !s.occurrences)
            break;
    }

    /* Clean up BEFORE asserting. A failed TEST_ASSERT_EQ records and continues,
     * so an exhausted retry budget would otherwise return with this stack-owned
     * KDPC still linked in the live queue -- a later drain would then follow a
     * pointer into a dead frame. In the expected case the drain already took
     * it and this is a no-op returning 0. */
    leftover = KeRemoveQueueDpc(&dpc);

    TEST_ASSERT_EQ((uint64_t)r, 1u, "drain: DPC was actually queued");
    TEST_ASSERT_EQ((uint64_t)okp, 1u, "drain: pre-drain snapshot taken");
    TEST_ASSERT_EQ((uint64_t)sp.truncated, 0u,
                   "drain: pre-drain snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)sp.occurrences, 1u, "drain: linked exactly once before drain");
    TEST_ASSERT_EQ((uint64_t)qp, 1u, "drain: queued flag set before drain");
    TEST_ASSERT_EQ((uint64_t)(sp.truncated || sp.depth == sp.list_len), 1u,
                   "drain: depth matches linked contents before drain");
    TEST_ASSERT_EQ((uint64_t)ok, 1u, "drain: post-drain snapshot taken");
    TEST_ASSERT_EQ((uint64_t)s.truncated, 0u,
                   "drain: post-drain snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s.occurrences, 0u, "drain: DPC left the queue");
    TEST_ASSERT_EQ((uint64_t)leftover, 0u, "drain: nothing left to clean up");
    TEST_ASSERT_EQ((uint64_t)dpc.queued, 0u, "drain: queued flag cleared");
    TEST_ASSERT_EQ((uint64_t)(s.truncated || s.depth == s.list_len), 1u,
                   "drain: depth matches linked contents after drain (pop decrement)");
}

/* Records that a threaded callback ran AND the IRQL it ran at. The IRQL is the
 * load-bearing half: a threaded DPC runs at PASSIVE_LEVEL in the worker, so a
 * callback observed at DISPATCH_LEVEL means the drain skipped the hand-off and
 * ran it inline -- a regression that mere absence from the normal queue cannot
 * distinguish from a correct hand-off. */
static volatile int      s_threaded_cancel_ran;
static volatile uint32_t s_threaded_cancel_irql;
static void dpc_threaded_cancel_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    s_threaded_cancel_irql = (uint32_t)KeGetCurrentIrql();
    s_threaded_cancel_ran  = 1;
}

/* Test: the threaded handoff decrements the NORMAL queue's depth as it moves
 * the KDPC onto the threaded list. It is the same pop-side site the plain
 * drain uses, but the handoff deliberately leaves the KDPC OWNED (queued=1) on
 * a second list, so a regression that unlinked without decrementing would
 * strand depth above the normal list length while ownership still looked
 * correct -- and neither the plain drain test nor the existing threaded
 * cancellation test would notice. Raising to DISPATCH_LEVEL keeps THIS CPU's
 * drain out of the way but does NOT exclude the all-CPU PASSIVE worker, so the
 * test tolerates losing the cancel race and flushes instead -- the stack-owned
 * KDPC must never outlive its frame while still reachable. */
static void test_dpc_threaded_handoff_depth(void)
{
    extern uint32_t dpc_drain_current_cpu(void);
    KDPC dpc;
    struct dpc_queue_sample s = {0, 0, 0, 0, 0};
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    KIRQL old;
    int r, ok = 0, rm, rounds;

    s_threaded_cancel_ran  = 0;
    s_threaded_cancel_irql = 0xFFu;
    KeInitializeThreadedDpc(&dpc, dpc_threaded_cancel_routine, (void *)0);
    /* HEAD-insert: one drain round runs at most DPC_BATCH_LIMIT callbacks, so a
     * tail-inserted fixture behind a legal ambient queue would never be handed
     * off and the occurrences==0 assertion below would fail for a reason that
     * has nothing to do with depth accounting. */
    KeSetImportanceDpc(&dpc, HighImportance);

    KeRaiseIrql(DISPATCH_LEVEL, &old);
    r  = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);  /* -> normal queue */
    for (rounds = 0; rounds < DPC_DRAIN_TEST_ROUNDS; rounds++) {
        dpc_drain_current_cpu();                        /* -> threaded list */
        ok = dpc_sample_queue(my_cpu, &dpc, &s);
        if (ok && !s.truncated && !s.occurrences)
            break;
    }
    rm = KeRemoveQueueDpc(&dpc);      /* may LOSE to the worker on another CPU */
    KeLowerIrql(old);

    /* The threaded worker is ONE all-CPU PASSIVE thread, so raising THIS CPU's
     * IRQL does not exclude it: on a multi-CPU boot it can pop the node off the
     * threaded list before the cancel above, clearing dpc.queued underneath the
     * read. Both outcomes are legal, so neither is asserted -- what must hold is
     * that this stack-owned KDPC is unreachable before the frame dies, which
     * means waiting for any in-flight threaded callback when the cancel lost. */
    if (!rm)
        KeFlushQueuedDpcs();

    TEST_ASSERT_EQ((uint64_t)r, 1u, "threaded: DPC was actually queued");
    TEST_ASSERT_EQ((uint64_t)ok, 1u, "threaded: snapshot taken");
    TEST_ASSERT_EQ((uint64_t)s.truncated, 0u, "threaded: snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s.occurrences, 0u,
                   "threaded: off the normal queue after handoff");
    TEST_ASSERT_EQ((uint64_t)(s.threaded_occurrences == 1u || s_threaded_cancel_ran == 1),
                   1u, "threaded: the decremented node went to the threaded list, not nowhere");
    TEST_ASSERT_EQ((uint64_t)(s.truncated || s.depth == s.list_len), 1u,
                   "threaded: normal-queue depth matches contents after handoff");
    TEST_ASSERT_EQ((uint64_t)dpc.queued, 0u,
                   "threaded: owned by nobody once cancelled or run");
    /* dpc_in_flight_threaded() is a single GLOBAL counter, so it is only this
     * test's business on the path where this test just flushed. */
    if (!rm)
        TEST_ASSERT_EQ((uint64_t)dpc_in_flight_threaded(), 0u,
                       "threaded: no threaded callback left in flight after the flush");
}

/* Sentinel written into a dpc_queue_sample before a call that must be refused,
 * so "left untouched" is checkable rather than assumed. */
#define DPC_SAMPLE_SENTINEL  0xEEu

/* Test: dpc_sample_queue() argument and scoping contract. An invalid cpu_id or
 * a NULL out pointer is refused with the caller's buffer untouched; a NULL
 * KDPC still yields a valid queue snapshot with no occurrences; and a KDPC
 * queued on THIS CPU is not counted on another CPU's queue -- occurrences is a
 * membership count for the sampled queue only, never a global "is it queued"
 * answer. */
static void test_dpc_sample_queue_contract(void)
{
    KDPC dpc;
    struct dpc_queue_sample s = {DPC_SAMPLE_SENTINEL, DPC_SAMPLE_SENTINEL,
                                 DPC_SAMPLE_SENTINEL, DPC_SAMPLE_SENTINEL,
                                 DPC_SAMPLE_SENTINEL};
    struct dpc_queue_sample s_null  = {0, 0, 0, 0, 0};
    struct dpc_queue_sample s_mine  = {0, 0, 0, 0, 0};
    struct dpc_queue_sample s_other = {0, 0, 0, 0, 0};
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    uint32_t other  = MAX_CPUS;
    KIRQL old;
    int bad_cpu, bad_max, bad_out, ins, ok_mine, ok_null, ok_other = 0, cleanup = 0;
    uint32_t i;

    for (i = 0; i < MAX_CPUS; i++) {
        if (i != my_cpu) {
            other = i;      /* any other slot, online or not -- the queue and */
            break;          /* its lock exist for every slot from phase 1 on. */
        }
    }

    KeInitializeDpc(&dpc, dpc_noop_routine, (void *)0);

    bad_cpu = dpc_sample_queue(MAX_CPUS, &dpc, &s);
    bad_max = dpc_sample_queue(0xFFFFFFFFu, &dpc, &s);
    bad_out = dpc_sample_queue(my_cpu, &dpc, (struct dpc_queue_sample *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    ins     = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    ok_mine = dpc_sample_queue(my_cpu, &dpc, &s_mine);
    ok_null = dpc_sample_queue(my_cpu, (const KDPC *)0, &s_null);
    if (other < MAX_CPUS)
        ok_other = dpc_sample_queue(other, &dpc, &s_other);
    cleanup = KeRemoveQueueDpc(&dpc);
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)bad_cpu, 0u, "sample: cpu_id == MAX_CPUS refused");
    TEST_ASSERT_EQ((uint64_t)bad_max, 0u, "sample: cpu_id == UINT32_MAX refused");
    TEST_ASSERT_EQ((uint64_t)bad_out, 0u, "sample: NULL out pointer refused");
    TEST_ASSERT_EQ((uint64_t)s.depth, (uint64_t)DPC_SAMPLE_SENTINEL,
                   "sample: refused call left depth untouched");
    TEST_ASSERT_EQ((uint64_t)s.list_len, (uint64_t)DPC_SAMPLE_SENTINEL,
                   "sample: refused call left list_len untouched");
    TEST_ASSERT_EQ((uint64_t)s.occurrences, (uint64_t)DPC_SAMPLE_SENTINEL,
                   "sample: refused call left occurrences untouched");
    TEST_ASSERT_EQ((uint64_t)s.truncated, (uint64_t)DPC_SAMPLE_SENTINEL,
                   "sample: refused call left truncated untouched");
    TEST_ASSERT_EQ((uint64_t)s.threaded_occurrences, (uint64_t)DPC_SAMPLE_SENTINEL,
                   "sample: refused call left threaded_occurrences untouched");
    TEST_ASSERT_EQ((uint64_t)ins, 1u, "sample: fixture DPC was actually queued");
    TEST_ASSERT_EQ((uint64_t)ok_mine, 1u, "sample: own-CPU snapshot taken");
    TEST_ASSERT_EQ((uint64_t)s_mine.truncated, 0u,
                   "sample: own-CPU snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s_mine.occurrences, 1u,
                   "sample: fixture DPC linked exactly once on its own CPU");
    TEST_ASSERT_EQ((uint64_t)ok_null, 1u, "sample: NULL dpc still snapshots the queue");
    TEST_ASSERT_EQ((uint64_t)s_null.occurrences, 0u, "sample: NULL dpc has no occurrences");
    TEST_ASSERT_EQ((uint64_t)s_null.truncated, 0u,
                   "sample: NULL-dpc snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)(s_null.truncated || s_null.depth == s_null.list_len), 1u,
                   "sample: NULL-dpc snapshot depth matches contents");
    /* No pre-seeded default: MAX_CPUS is 16, so a slot other than the caller's
     * always exists and the call must actually have been made. Seeding ok_other
     * to 1 would let this assertion pass with nothing sampled. */
    TEST_ASSERT_EQ((uint64_t)(other < MAX_CPUS), 1u, "sample: another CPU slot exists");
    TEST_ASSERT_EQ((uint64_t)ok_other, 1u, "sample: another CPU's slot snapshots");
    TEST_ASSERT_EQ((uint64_t)s_other.truncated, 0u,
                   "sample: another CPU's snapshot walked the whole queue");
    TEST_ASSERT_EQ((uint64_t)s_other.occurrences, 0u,
                   "sample: KDPC on this CPU is not counted on another CPU's queue");
    TEST_ASSERT_EQ((uint64_t)(s_other.truncated || s_other.depth == s_other.list_len), 1u,
                   "sample: another CPU's snapshot depth matches contents");
    /* The fixture is stack-owned: prove it left the queue before the frame does. */
    TEST_ASSERT_EQ((uint64_t)cleanup, 1u, "sample: fixture DPC unlinked before return");
}

/* Test: HighImportance DPC is head-inserted ahead of an earlier queued DPC. */
static void test_dpc_high_importance_head(void)
{
    KDPC dpc_med, dpc_high;
    struct dpc_queue *q = dpc_this_cpu_queue();
    KIRQL old;
    void *head_after;

    KeInitializeDpc(&dpc_med, dpc_noop_routine, (void *)0);
    KeInitializeDpc(&dpc_high, dpc_noop_routine, (void *)0);
    KeSetImportanceDpc(&dpc_high, HighImportance);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeInsertQueueDpc(&dpc_med, (void *)0, (void *)0);    /* tail */
    KeInsertQueueDpc(&dpc_high, (void *)0, (void *)0);   /* HighImportance -> head */
    head_after = (void *)q->head;
    KeRemoveQueueDpc(&dpc_high);
    KeRemoveQueueDpc(&dpc_med);
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)(uintptr_t)head_after, (uint64_t)(uintptr_t)&dpc_high,
                   "HighImportance DPC head-inserted ahead of queued Medium");
}

/* Test: KDPC_IMPORTANCE numeric values match the WDK wdm.h ABI ordering, so a
 * binary/WDK-facing caller passing the raw Windows value (High == 2) gets the
 * head-insert and the rest tail-queue. Guards against the enum being reordered. */
static void test_dpc_importance_abi_values(void)
{
    TEST_ASSERT_EQ((uint64_t)LowImportance,        0u, "LowImportance == 0 (WDK)");
    TEST_ASSERT_EQ((uint64_t)MediumImportance,     1u, "MediumImportance == 1 (WDK)");
    TEST_ASSERT_EQ((uint64_t)HighImportance,       2u, "HighImportance == 2 (WDK)");
    TEST_ASSERT_EQ((uint64_t)MediumHighImportance, 3u, "MediumHighImportance == 3 (WDK)");
}

/* DPC drain callback: records that it ran and at what IRQL. */
static volatile int      g_dpc_drain_ran;
static volatile uint32_t g_dpc_drain_irql;
static volatile int      g_dpc_drain_executing;   /* KeIsExecutingDpc() inside the routine */
static void dpc_drain_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    g_dpc_drain_irql = (uint32_t)KeGetCurrentIrql();
    g_dpc_drain_executing = KeIsExecutingDpc();
    g_dpc_drain_ran  = 1;
}

/* Test: KiDispatchDpc drains the queue and runs the callback at DISPATCH_LEVEL. */
static void test_dpc_drain_executes(void)
{
    KDPC dpc;
    g_dpc_drain_ran  = 0;
    g_dpc_drain_irql = 0xFF;
    g_dpc_drain_executing = 0;
    TEST_ASSERT_EQ((uint64_t)KeIsExecutingDpc(), 0u, "a thread is not executing a DPC");
    KeInitializeDpc(&dpc, dpc_drain_routine, (void *)0);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    /* Drain synchronously. (If a timer tick drained it first the callback has
     * already run -- either way it executes exactly once at DISPATCH_LEVEL.) */
    KiDispatchDpc();
    TEST_ASSERT_EQ((uint64_t)g_dpc_drain_ran, 1u, "DPC callback executed by drain");
    TEST_ASSERT_EQ((uint64_t)g_dpc_drain_irql, (uint64_t)DISPATCH_LEVEL,
                   "DPC callback ran at DISPATCH_LEVEL");
    TEST_ASSERT_EQ((uint64_t)g_dpc_drain_executing, 1u, "KeIsExecutingDpc is true inside the routine");
    TEST_ASSERT_EQ((uint64_t)KeIsExecutingDpc(), 0u, "and false again once it returned");
}

/* Test: KeFlushQueuedDpcs (PASSIVE_LEVEL caller) runs the DPC callback at
 * DISPATCH_LEVEL, not the caller's level. */
static void test_dpc_flush_runs_at_dispatch(void)
{
    KDPC dpc;
    g_dpc_drain_ran  = 0;
    g_dpc_drain_irql = 0xFF;
    KeInitializeDpc(&dpc, dpc_drain_routine, (void *)0);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    KeFlushQueuedDpcs();   /* called from PASSIVE_LEVEL */
    TEST_ASSERT_EQ((uint64_t)g_dpc_drain_ran, 1u, "KeFlushQueuedDpcs ran the DPC callback");
    TEST_ASSERT_EQ((uint64_t)g_dpc_drain_irql, (uint64_t)DISPATCH_LEVEL,
                   "flush ran the callback at DISPATCH_LEVEL");
}

/* ---- A thread runs at its own IRQL --------------------------------------- */

#define LEVEL_TEST_TICKS     (SCHED_QUANTUM * 2u + 2u)
#define LEVEL_TEST_LIMIT_NS  2000000000ULL
/* A second bound for every wait: uptime_ns() can stand still with the timer. */
#define LEVEL_TEST_SPINS     64000000u

/* A sibling that counts its turns and records the highest level it ran at. */
struct level_sibling {
    volatile uint32_t stop;
    volatile uint32_t turns;
    volatile uint32_t max_irql;
    volatile uint32_t last_tpr;
    volatile uint32_t first_irql;  /* the level it started at */
    volatile uint32_t keep_cpu;    /* spin instead of yielding: only a tick ends a turn */
    volatile uint32_t gave_up;     /* no tick came while it kept the CPU */
    KIRQL             run_at;      /* the level it raises itself to first */
};

static void level_sibling_entry(void *arg)
{
    struct level_sibling *ls = (struct level_sibling *)arg;
    uint32_t kept = 0;
    KIRQL old;

    ls->first_irql = (uint32_t)KeGetCurrentIrql();
    KeRaiseIrql(ls->run_at, &old);
    while (!__atomic_load_n(&ls->stop, __ATOMIC_ACQUIRE)) {
        uint32_t now = (uint32_t)KeGetCurrentIrql();

        if (now > ls->max_irql)
            ls->max_irql = now;
        __atomic_fetch_add(&ls->turns, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&ls->keep_cpu, __ATOMIC_ACQUIRE) && !ls->gave_up) {
            if (++kept >= LEVEL_TEST_SPINS)
                ls->gave_up = 1u;
            __asm__ volatile("pause");
            continue;
        }
        if (lapic_available())
            ls->last_tpr = lapic_read(LAPIC_REG_TPR) & 0xFFu;
        yield();
    }
    /* Whatever level a broken switch left here, the thread ends at its own. */
    if (KeGetCurrentIrql() > old)
        KeLowerIrql(old);
}

static int level_sibling_start(struct level_sibling *ls, KIRQL run_at)
{
    int tid, i;

    memset(ls, 0, sizeof(*ls));
    ls->run_at = run_at;
    tid = kthread_create(level_sibling_entry, ls, 0);
    for (i = 0; tid > 0 && i < 100000 && !ls->turns; i++)
        yield();
    return tid;
}

static void level_sibling_end(struct level_sibling *ls, int tid)
{
    __atomic_store_n(&ls->stop, 1u, __ATOMIC_RELEASE);
    if (tid > 0)
        thread_join((uint32_t)tid);
}

struct level_dpc {
    struct level_sibling *ls;
    uint32_t turns_before, turns_after, ticks, isr_depth, irql_after, slice;
};

/* Runs at DISPATCH_LEVEL with the TPR at 0, which is what KeRaiseIrql leaves
 * between its level store and its TPR write, for more ticks than a quantum. */
static void level_dpc_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    struct level_dpc *ld = (struct level_dpc *)ctx;
    uint64_t start = system_get_ticks(), limit = uptime_ns() + LEVEL_TEST_LIMIT_NS;
    uint32_t tpr = 0, spins = 0;

    (void)dpc; (void)a1; (void)a2;
    ld->isr_depth = smp_this_cpu()->isr_depth;
    ld->turns_before = __atomic_load_n(&ld->ls->turns, __ATOMIC_ACQUIRE);
    if (!ld->isr_depth) {
        __asm__ volatile("sti");     /* the test queued and dispatched with them off */
        if (lapic_available()) {
            tpr = lapic_read(LAPIC_REG_TPR);
            lapic_write(LAPIC_REG_TPR, 0);
        }
        while (system_get_ticks() - start < LEVEL_TEST_TICKS &&
               uptime_ns() < limit && ++spins < LEVEL_TEST_SPINS)
            __asm__ volatile("pause");
        if (lapic_available())
            lapic_write(LAPIC_REG_TPR, tpr);
        __asm__ volatile("cli");
    }
    ld->slice = sched_test_slice_ticks();
    ld->ticks = (uint32_t)(system_get_ticks() - start);
    ld->irql_after = (uint32_t)KeGetCurrentIrql();
    ld->turns_after = __atomic_load_n(&ld->ls->turns, __ATOMIC_ACQUIRE);
}

/* A tick that lands while KiDispatchDpc holds DISPATCH_LEVEL does not switch
 * threads, and no other thread ever runs at that level. */
static void test_sched_tick_at_dispatch_keeps_thread(void)
{
    struct level_sibling ls;
    struct level_dpc ld;
    KDPC dpc;
    KIRQL old;
    uint32_t violations = smp_this_cpu()->irql_violations;
    uint32_t turns, spins = 0;
    uint64_t limit, flags;
    int tid, queued;

    memset(&ld, 0, sizeof(ld));
    ld.ls = &ls;
    tid = level_sibling_start(&ls, PASSIVE_LEVEL);
    TEST_ASSERT(tid > 0 && ls.turns, "the sibling runs");

    KeInitializeDpc(&dpc, level_dpc_routine, &ld);
    KeSetImportanceDpc(&dpc, HighImportance);
    scheduler_enable();
    /* Interrupts off from the queueing to the callback, so no tick takes the DPC
     * first: with the PIT there is no TPR to hold it off. */
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    flags = local_irq_save();
    queued = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    KiDispatchDpc();
    local_irq_restore(flags);
    KeLowerIrql(old);

    /* The expired quantum is taken once the thread is below DISPATCH_LEVEL. */
    turns = __atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE);
    limit = uptime_ns() + LEVEL_TEST_LIMIT_NS;
    while (__atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE) == turns && uptime_ns() < limit &&
           ++spins < LEVEL_TEST_SPINS)
        __asm__ volatile("pause");
    turns = __atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE) - turns;
    scheduler_disable();
    level_sibling_end(&ls, tid);

    TEST_ASSERT_EQ((uint64_t)queued, 1u, "the DPC was queued");
    TEST_ASSERT_EQ((uint64_t)ld.isr_depth, 0u, "it ran in a thread, not in an interrupt");
    TEST_ASSERT(ld.ticks >= LEVEL_TEST_TICKS, "more ticks than a quantum landed in it");
    TEST_ASSERT_EQ((uint64_t)(ld.turns_after - ld.turns_before), 0u,
                   "no other thread ran while this one held DISPATCH_LEVEL");
    TEST_ASSERT_EQ((uint64_t)ld.irql_after, (uint64_t)DISPATCH_LEVEL,
                   "the DPC is still at DISPATCH_LEVEL after the ticks");
    TEST_ASSERT_EQ((uint64_t)ls.max_irql, (uint64_t)PASSIVE_LEVEL,
                   "the sibling only ever ran at its own level");
    TEST_ASSERT(ld.slice >= SCHED_QUANTUM,
                "its slice stays expired, so the next tick below that level switches");
    TEST_ASSERT(turns >= 1u, "the tick switches again once the level is down");
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)old, "the caller is back at its level");
    TEST_ASSERT_EQ((uint64_t)(smp_this_cpu()->irql_violations - violations), 0u,
                   "no IRQL violation");
}

/* The timer switches a thread at APC_LEVEL out and back: it returns at APC_LEVEL,
 * and the PASSIVE_LEVEL thread it made way for ran at its own. */
static void test_sched_tick_keeps_apc_level(void)
{
    struct level_sibling ls;
    uint32_t violations = smp_this_cpu()->irql_violations;
    uint32_t wrong = 0, round, seen, spins, switched = 0;
    uint64_t limit;
    KIRQL old;
    int tid;

    tid = level_sibling_start(&ls, PASSIVE_LEVEL);
    KeRaiseIrql(APC_LEVEL, &old);
    scheduler_enable();
    __atomic_store_n(&ls.keep_cpu, 1u, __ATOMIC_RELEASE);
    for (round = 0; tid > 0 && round < 3u; round++) {
        /* Neither thread yields, so a tick makes every switch, both ways. */
        seen = __atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE);
        limit = uptime_ns() + LEVEL_TEST_LIMIT_NS;
        spins = 0;
        while (__atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE) == seen &&
               uptime_ns() < limit && ++spins < LEVEL_TEST_SPINS)
            __asm__ volatile("pause");
        if (__atomic_load_n(&ls.turns, __ATOMIC_ACQUIRE) != seen)
            switched++;
        if (KeGetCurrentIrql() != APC_LEVEL)
            wrong++;
    }
    __atomic_store_n(&ls.keep_cpu, 0u, __ATOMIC_RELEASE);
    scheduler_disable();
    if (KeGetCurrentIrql() > old)
        KeLowerIrql(old);
    level_sibling_end(&ls, tid);
    TEST_ASSERT_EQ((uint64_t)switched, 3u, "the tick switched to the sibling each time");
    TEST_ASSERT_EQ((uint64_t)ls.gave_up, 0u, "and a tick took the CPU back from it");
    TEST_ASSERT_EQ((uint64_t)wrong, 0u, "and back to this thread at APC_LEVEL");
    TEST_ASSERT_EQ((uint64_t)ls.max_irql, (uint64_t)PASSIVE_LEVEL, "the sibling at its own");
    TEST_ASSERT_EQ((uint64_t)(smp_this_cpu()->irql_violations - violations), 0u,
                   "no IRQL violation");
}

/* Two threads at different levels that yield to each other each keep their own. */
static void test_sched_yield_keeps_own_level(void)
{
    struct level_sibling ls;
    uint32_t violations = smp_this_cpu()->irql_violations;
    uint32_t wrong = 0, i, turns;
    KIRQL old, here = KeGetCurrentIrql();
    int tid;

    tid = level_sibling_start(&ls, APC_LEVEL);
    turns = ls.turns;
    for (i = 0; i < 20u; i++) {
        yield();
        if (KeGetCurrentIrql() != here)
            wrong++;
    }
    turns = ls.turns - turns;
    if (KeGetCurrentIrql() > here)
        KeLowerIrql(here);
    level_sibling_end(&ls, tid);
    TEST_ASSERT(tid > 0 && turns > 0, "the APC_LEVEL sibling took turns");
    TEST_ASSERT_EQ((uint64_t)wrong, 0u, "this thread stayed at its own level");
    TEST_ASSERT_EQ((uint64_t)ls.max_irql, (uint64_t)APC_LEVEL, "the sibling at APC_LEVEL");

    /* Created here, first run by a yield from APC_LEVEL. */
    memset(&ls, 0, sizeof(ls));
    ls.first_irql = 0xEEu;
    tid = kthread_create(level_sibling_entry, &ls, 0);
    KeRaiseIrql(APC_LEVEL, &old);
    wrong = 0;
    for (i = 0; tid > 0 && i < 100000u && !ls.turns; i++)
        yield();
    for (i = 0; i < 20u; i++) {
        yield();
        if (KeGetCurrentIrql() != APC_LEVEL)
            wrong++;
    }
    if (KeGetCurrentIrql() > old)
        KeLowerIrql(old);
    level_sibling_end(&ls, tid);
    TEST_ASSERT_EQ((uint64_t)wrong, 0u, "a thread at APC_LEVEL comes back at APC_LEVEL");
    TEST_ASSERT_EQ((uint64_t)ls.first_irql, (uint64_t)PASSIVE_LEVEL,
                   "a thread first run from APC_LEVEL starts at PASSIVE_LEVEL");
    TEST_ASSERT_EQ((uint64_t)ls.max_irql, (uint64_t)PASSIVE_LEVEL,
                   "and stays there");
    TEST_ASSERT_EQ((uint64_t)(smp_this_cpu()->irql_violations - violations), 0u,
                   "a yield at or below APC_LEVEL is no violation");
}

/* A yield at DISPATCH_LEVEL is reported, and does not take the timer away from
 * the thread that runs next. */
static void test_sched_yield_at_dispatch_reported(void)
{
    struct level_sibling ls;
    uint32_t violations, turns;
    KIRQL old, after;
    int tid;

    TEST_KLOG_EXPECT("irql", "IRQL violation in yield: CPU 0 at IRQL 2, max allowed 1");
    tid = level_sibling_start(&ls, PASSIVE_LEVEL);
    violations = smp_this_cpu()->irql_violations;
    turns = ls.turns;
    ls.last_tpr = 0xEEu;
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    yield();
    after = KeGetCurrentIrql();
    violations = smp_this_cpu()->irql_violations - violations;
    turns = ls.turns - turns;
    if (after > old)
        KeLowerIrql(old);
    if (lapic_available()) {
        TEST_ASSERT_EQ((uint64_t)ls.last_tpr, 0u, "the next thread has the timer unmasked");
        TEST_ASSERT_EQ((uint64_t)(lapic_read(LAPIC_REG_TPR) & 0xFFu), 0u,
                       "and so has this one once it lowers");
    }
    level_sibling_end(&ls, tid);
    TEST_ASSERT_EQ((uint64_t)violations, 1u, "one violation");
    TEST_ASSERT(turns >= 1u, "the sibling ran");
    TEST_ASSERT_EQ((uint64_t)ls.max_irql, (uint64_t)PASSIVE_LEVEL, "at its own level");
    TEST_ASSERT_EQ((uint64_t)after, (uint64_t)DISPATCH_LEVEL, "this thread came back at its own");
}

struct tick_dpc_level {
    volatile uint32_t ran, isr_depth, if_after, irql_after, tpr_after;
};

/* What KeSynchronizeExecution does from a DPC: up to a device level and back. */
static void tick_dpc_level_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    struct tick_dpc_level *td = (struct tick_dpc_level *)ctx;
    uint64_t flags;
    KIRQL old;

    (void)dpc; (void)a1; (void)a2;
    KeRaiseIrql(HIGH_LEVEL, &old);
    KeLowerIrql(old);
    flags = local_irq_save();
    td->if_after = (flags & 0x200u) ? 1u : 0u;
    td->isr_depth = smp_this_cpu()->isr_depth;
    td->irql_after = smp_this_cpu()->current_irql;
    td->tpr_after = lapic_available() ? (lapic_read(LAPIC_REG_TPR) & 0xFFu) : 0u;
    local_irq_restore(flags);
    __atomic_store_n(&td->ran, 1u, __ATOMIC_RELEASE);
}

/* A DPC the timer interrupt drains may raise and lower its level: the interrupt
 * still ends with the TPR it found and never turns interrupts on inside itself,
 * so the thread it interrupted keeps its timer. */
static void test_irql_in_interrupt_leaves_hardware(void)
{
    struct tick_dpc_level td;
    KDPC dpc;
    uint64_t start, limit;
    uint32_t tpr_thread = 0, round, spins;

    for (round = 0; round < 50u; round++) {
        memset((void *)&td, 0, sizeof(td));
        KeInitializeDpc(&dpc, tick_dpc_level_routine, (void *)&td);
        KeSetImportanceDpc(&dpc, HighImportance);
        limit = uptime_ns() + LEVEL_TEST_LIMIT_NS;
        spins = 0;
        KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
        while (!__atomic_load_n(&td.ran, __ATOMIC_ACQUIRE) && uptime_ns() < limit &&
               ++spins < LEVEL_TEST_SPINS)
            __asm__ volatile("pause");
        if (!td.ran)
            KeRemoveQueueDpc(&dpc);
        if (lapic_available())
            tpr_thread = lapic_read(LAPIC_REG_TPR) & 0xFFu;
        if (!td.ran || td.isr_depth)
            break;      /* a lower elsewhere drained it: try another tick */
    }
    /* A mask left behind is taken off before the wait that needs the timer. */
    if (lapic_available() && tpr_thread)
        lapic_write(LAPIC_REG_TPR, irql_to_tpr(KeGetCurrentIrql()));
    start = system_get_ticks();
    limit = uptime_ns() + LEVEL_TEST_LIMIT_NS;
    spins = 0;
    while (system_get_ticks() - start < 2u && uptime_ns() < limit &&
           ++spins < LEVEL_TEST_SPINS)
        __asm__ volatile("pause");
    start = system_get_ticks() - start;

    TEST_ASSERT_EQ((uint64_t)td.ran, 1u, "the timer drained the DPC");
    TEST_ASSERT(td.isr_depth > 0u, "inside the interrupt");
    TEST_ASSERT_EQ((uint64_t)td.irql_after, (uint64_t)DISPATCH_LEVEL, "back at DISPATCH_LEVEL");
    TEST_ASSERT_EQ((uint64_t)td.if_after, 0u, "interrupts stay off inside the interrupt");
    TEST_ASSERT_EQ((uint64_t)td.tpr_after, 0u, "the TPR was not written");
    TEST_ASSERT_EQ((uint64_t)tpr_thread, 0u, "the interrupted thread has the timer unmasked");
    TEST_ASSERT(start >= 2u, "and the ticks keep coming");
}

/* ---- Section 9: Timer-DPC association (kernel_timer_t) -------------------- */

static void ktimer_dpc_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
}

/* One scan, and how often it fired `t`: a timer of the system may be due at the same tick. */
static uint32_t ktimer_expire_counting(kernel_timer_t *t)
{
    (void)ktimer_test_watch(t);
    (void)ktimer_expire_current_cpu();
    return ktimer_test_watch((kernel_timer_t *)0);
}

/* Test: KeInitializeTimer field defaults. */
static void test_ktimer_init_fields(void)
{
    kernel_timer_t t;
    KeInitializeTimer(&t);
    TEST_ASSERT_EQ((uint64_t)t.active, 0u, "init: timer not active");
    TEST_ASSERT_EQ((uint64_t)t.cpu, (uint64_t)MAX_CPUS, "init: cpu invalid");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)t.dpc, 0u, "init: no dpc bound");
    TEST_ASSERT_EQ((uint64_t)t.period_ticks, 0u, "init: period 0");
}

/* Test: KeSetTimerEx arms on the BSP service CPU; KeCancelTimer returns prior
 * armed state and clears it; a second cancel returns 0. HIGH_LEVEL-protected
 * so the live timer ISR cannot scan/fire the list mid-test. */
static void test_ktimer_set_cancel(void)
{
    kernel_timer_t t;
    KDPC dpc;
    KIRQL old;
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    uint32_t armed, armed_cpu;
    int cancel_armed, cancel_idle;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&t, system_get_ticks() + 1000000ull, 0, &dpc);  /* far future */
    armed       = t.active;
    armed_cpu   = t.cpu;
    cancel_armed = KeCancelTimer(&t);
    cancel_idle  = KeCancelTimer(&t);
    KeLowerIrql(old);

    (void)my_cpu;
    TEST_ASSERT_EQ((uint64_t)armed, 1u, "KeSetTimerEx arms timer (active)");
    TEST_ASSERT_EQ((uint64_t)armed_cpu, 0u, "armed on BSP service CPU (0)");
    TEST_ASSERT_EQ((uint64_t)cancel_armed, 1u, "cancel of armed returns 1");
    TEST_ASSERT_EQ((uint64_t)t.active, 0u, "cancel clears active");
    TEST_ASSERT_EQ((uint64_t)cancel_idle, 0u, "cancel of idle returns 0");
}

/* Test: a due single-shot timer fires once -- queues its DPC and goes inactive.
 * Drives expiry deterministically (due == now) instead of waiting for ticks. */
static void test_ktimer_single_shot_fires(void)
{
    kernel_timer_t t, other;
    KDPC dpc;
    KIRQL old;
    uint32_t fired, queued_after, active_after;
    void *arg1_after, *arg2_after;

    KeInitializeTimer(&other);
    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&other, system_get_ticks(), 0, (KDPC *)0);   /* due in the same scan */
    KeSetTimerEx(&t, system_get_ticks(), 0, &dpc);   /* due now */
    fired        = ktimer_expire_counting(&t);
    queued_after = dpc.queued;
    active_after = t.active;
    arg1_after   = dpc.system_arg1;                   /* must be the timer */
    arg2_after   = dpc.system_arg2;                   /* must be NULL */
    KeRemoveQueueDpc(&dpc);                            /* clean up queued DPC */
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "single-shot fired once");
    TEST_ASSERT_EQ((uint64_t)queued_after, 1u, "fired timer queued its DPC");
    TEST_ASSERT_EQ((uint64_t)active_after, 0u, "single-shot inactive after fire");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)arg1_after, (uint64_t)(uintptr_t)&t,
                   "DPC arg1 is the timer (KeInsertQueueDpcOnCpu service-CPU handoff)");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)arg2_after, 0u, "DPC arg2 is NULL");
}

/* Test: a periodic timer re-arms (stays active, due advanced past now) on fire. */
static void test_ktimer_periodic_rearm(void)
{
    kernel_timer_t t;
    KDPC dpc;
    KIRQL old;
    uint64_t now, due_after;
    uint32_t fired, active_after;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    now          = system_get_ticks();
    KeSetTimerEx(&t, now, 5, &dpc);   /* due now, 5-tick period */
    fired        = ktimer_expire_counting(&t);
    active_after = t.active;
    due_after    = t.due_time_ticks;
    KeRemoveQueueDpc(&dpc);
    KeCancelTimer(&t);                 /* stop the periodic */
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "periodic fired once this pass");
    TEST_ASSERT_EQ((uint64_t)active_after, 1u, "periodic stays active (re-armed)");
    TEST_ASSERT(due_after > now, "periodic due advanced past now");
}

/* Test: a NULL-DPC timer fires (unlinks) without queueing a DPC or crashing. */
static void test_ktimer_null_dpc_fires(void)
{
    kernel_timer_t t;
    KIRQL old;
    uint32_t fired, active_after;

    KeInitializeTimer(&t);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&t, system_get_ticks(), 0, (KDPC *)0);  /* due now, no DPC */
    fired        = ktimer_expire_counting(&t);
    active_after = t.active;
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "NULL-dpc single-shot still counts as fired");
    TEST_ASSERT_EQ((uint64_t)active_after, 0u, "NULL-dpc single-shot inactive after fire");
}

/* Test: a not-yet-due timer does NOT fire -- pins the `now >= due` guard so an
 * inverted comparison or unconditional expiry is caught. */
static void test_ktimer_future_no_fire(void)
{
    kernel_timer_t t;
    KDPC dpc;
    KIRQL old;
    uint32_t fired, queued_after, active_after;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&t, system_get_ticks() + 1000000ull, 0, &dpc);  /* far future */
    fired        = ktimer_expire_counting(&t);
    queued_after = dpc.queued;
    active_after = t.active;
    KeCancelTimer(&t);                                /* clean up */
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 0u, "future timer does not fire");
    TEST_ASSERT_EQ((uint64_t)queued_after, 0u, "future timer queues no DPC");
    TEST_ASSERT_EQ((uint64_t)active_after, 1u, "future timer stays active");
}

/* Test: re-arming an active timer via KeSetTimerEx replaces its DPC -- only the
 * new DPC is queued on the next expiry, the old one is not (no stale list
 * entry / double-link). */
static void test_ktimer_rearm_replaces_dpc(void)
{
    kernel_timer_t t;
    KDPC dpc_a, dpc_b;
    KIRQL old;
    uint32_t a_queued, b_queued, fired, active_after;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc_a, ktimer_dpc_routine, (void *)0);
    KeInitializeDpc(&dpc_b, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&t, system_get_ticks() + 1000000ull, 0, &dpc_a);  /* future, DPC A */
    KeSetTimerEx(&t, system_get_ticks(), 0, &dpc_b);               /* re-arm due-now, DPC B */
    fired        = ktimer_expire_counting(&t);
    a_queued     = dpc_a.queued;
    b_queued     = dpc_b.queued;
    active_after = t.active;
    KeRemoveQueueDpc(&dpc_b);
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "re-armed timer fires once");
    TEST_ASSERT_EQ((uint64_t)b_queued, 1u, "new DPC (B) queued on expiry");
    TEST_ASSERT_EQ((uint64_t)a_queued, 0u, "old DPC (A) NOT queued (replaced)");
    TEST_ASSERT_EQ((uint64_t)active_after, 0u, "single-shot inactive after fire");
}

/* Test: an overdue periodic timer re-arms in BOUNDED time (O(1), not one
 * iteration per missed period) and advances strictly past now -- pins the
 * fix for the unbounded catch-up loop. */
static void test_ktimer_overdue_periodic_bounded(void)
{
    kernel_timer_t t;
    KDPC dpc;
    KIRQL old;
    uint64_t now, due_after;
    uint32_t fired, active_after;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);

    KeRaiseIrql(HIGH_LEVEL, &old);
    now = system_get_ticks();
    /* Far overdue with period 1: the old do/while would spin `now` times under
     * the lock; the O(1) re-arm advances once to now+1. */
    KeSetTimerEx(&t, (now > 100000ull) ? (now - 100000ull) : 0, 1, &dpc);
    fired        = ktimer_expire_counting(&t);
    active_after = t.active;
    due_after    = t.due_time_ticks;
    KeRemoveQueueDpc(&dpc);
    KeCancelTimer(&t);
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "overdue periodic fires exactly once");
    TEST_ASSERT_EQ((uint64_t)active_after, 1u, "overdue periodic re-armed (active)");
    TEST_ASSERT(due_after > now, "overdue periodic due advanced strictly past now");
}

/* Test: a timer-associated DPC targeted (via KeSetTargetProcessorDpc) to a
 * non-service CPU is normalized to the service CPU at expiry, so it drains in the
 * tick that fired it rather than after a wake IPI to the target. */
static void test_ktimer_dpc_target_normalized(void)
{
    kernel_timer_t t;
    KDPC dpc;
    KIRQL old;
    uint32_t fired, queued_cpu_after, target_after;

    KeInitializeTimer(&t);
    KeInitializeDpc(&dpc, ktimer_dpc_routine, (void *)0);
    KeSetTargetProcessorDpc(&dpc, 1);   /* caller targets a non-service CPU */

    KeRaiseIrql(HIGH_LEVEL, &old);
    KeSetTimerEx(&t, system_get_ticks(), 0, &dpc);   /* due now */
    fired            = ktimer_expire_counting(&t);
    queued_cpu_after = dpc.queued_cpu;
    target_after     = dpc.cpu_target;               /* must be UNMUTATED */
    KeRemoveQueueDpc(&dpc);
    KeLowerIrql(old);

    TEST_ASSERT_EQ((uint64_t)fired, 1u, "targeted-DPC timer fired");
    TEST_ASSERT_EQ((uint64_t)queued_cpu_after, 0u,
                   "timer DPC pinned to service CPU (not the AP target)");
    TEST_ASSERT_EQ((uint64_t)target_after, 1u,
                   "caller cpu_target preserved (not mutated by ktimer)");
}

/* ---- Section 10: KINTERRUPT / KeSynchronizeExecution + ISR DPC helper ---- */

static volatile int      g_kisync_ran;
static volatile uint32_t g_kisync_irql;
static int kisync_routine(void *ctx)
{
    g_kisync_irql = (uint32_t)KeGetCurrentIrql();
    g_kisync_ran  = 1;
    return (int)(uintptr_t)ctx;   /* propagate a marker as the BOOLEAN result */
}

/* Test: KeInitializeInterrupt field defaults. */
static void test_kinterrupt_init_fields(void)
{
    KINTERRUPT ki;
    KeInitializeInterrupt(&ki, 0x40);
    TEST_ASSERT_EQ((uint64_t)ki.vector, 0x40u, "init: vector stored");
    TEST_ASSERT_EQ((uint64_t)ki.active_cpu, (uint64_t)MAX_CPUS, "init: no ISR active");
    TEST_ASSERT_EQ((uint64_t)ki.sync_irql, (uint64_t)vector_to_irql(0x40),
                   "init: sync_irql = vector DIRQL");
    TEST_ASSERT_EQ((uint64_t)ki.connected, 0u, "init: not connected");
}

/* Test: KeSynchronizeExecution runs the routine at SynchronizeIrql under the
 * lock, propagates its BOOLEAN result, and restores active_cpu. */
static void test_kinterrupt_synchronize_runs(void)
{
    KINTERRUPT ki;
    int ret;
    KeInitializeInterrupt(&ki, 0x40);
    g_kisync_ran = 0; g_kisync_irql = 0xFF;
    ret = KeSynchronizeExecution(&ki, kisync_routine, (void *)(uintptr_t)7);
    TEST_ASSERT_EQ((uint64_t)g_kisync_ran, 1u, "KeSynchronizeExecution ran the routine");
    TEST_ASSERT_EQ((uint64_t)ret, 7u, "routine BOOLEAN result propagated");
    TEST_ASSERT_EQ((uint64_t)g_kisync_irql, (uint64_t)vector_to_irql(0x40),
                   "routine ran at SynchronizeIrql (DIRQL)");
    TEST_ASSERT_EQ((uint64_t)ki.active_cpu, (uint64_t)MAX_CPUS, "active_cpu restored");
}

/* Test: a call from inside the interrupt's own ISR (active_cpu == this CPU) is
 * rejected (returns FALSE) instead of deadlocking, and does NOT run the routine. */
static void test_kinterrupt_self_isr_rejected(void)
{
    KINTERRUPT ki;
    int ret;
    uint32_t rejects_before, rejects_after;
    KeInitializeInterrupt(&ki, 0x40);
    ki.active_cpu = smp_this_cpu()->cpu_id;   /* simulate "in this vector's ISR" */
    g_kisync_ran = 0;
    rejects_before = KeGetSelfIsrRejectCount();
    ret = KeSynchronizeExecution(&ki, kisync_routine, (void *)(uintptr_t)7);
    rejects_after = KeGetSelfIsrRejectCount();
    TEST_ASSERT_EQ((uint64_t)ret, 0u, "self-ISR call rejected (returns FALSE)");
    TEST_ASSERT_EQ((uint64_t)g_kisync_ran, 0u, "routine NOT run on self-ISR reject");
    TEST_ASSERT_EQ((uint64_t)rejects_after, (uint64_t)(rejects_before + 1),
                   "self-ISR reject bumps the lock-free diagnostic counter (no klog)");
}

/* Test: KeRequestDpcFromIsr enqueues the DPC (thin KeInsertQueueDpc wrapper). */
static void test_kerequestdpc_enqueues(void)
{
    KDPC dpc;
    KIRQL old;
    uint32_t queued;
    KeInitializeDpc(&dpc, dpc_noop_routine, (void *)0);
    KeRaiseIrql(HIGH_LEVEL, &old);
    KeRequestDpcFromIsr(&dpc, (void *)0, (void *)0);
    queued = dpc.queued;
    KeRemoveQueueDpc(&dpc);
    KeLowerIrql(old);
    TEST_ASSERT_EQ((uint64_t)queued, 1u, "KeRequestDpcFromIsr enqueues the DPC");
}

static void kinterrupt_dummy_irq(uint8_t v, void *c) { (void)v; (void)c; }

/* Test: KeConnectInterrupt binds only an EXCLUSIVE OWNED vector under the route
 * lock -- an unowned (no-handler) vector is rejected; a second DIFFERENT
 * KINTERRUPT on the same vector is rejected; re-binding the SAME object is
 * idempotent. Registers a dummy handler on a high unused vector, then cleans up. */
static void test_kinterrupt_bind_exclusive(void)
{
    KINTERRUPT ki_a, ki_b;
    int unowned, c1, c2, c3;
    KeInitializeInterrupt(&ki_a, 0xED);
    KeInitializeInterrupt(&ki_b, 0xED);
    unowned = KeConnectInterrupt(&ki_a);              /* no handler -> rejected */
    irq_register(0xED, kinterrupt_dummy_irq, (void *)0, "ktest");
    c1 = KeConnectInterrupt(&ki_a);                   /* owned vector -> binds */
    c2 = KeConnectInterrupt(&ki_a);                   /* same ki -> idempotent */
    c3 = KeConnectInterrupt(&ki_b);                   /* different ki -> rejected */
    KeDisconnectInterrupt(&ki_a);
    irq_unregister(0xED);
    TEST_ASSERT_EQ((uint64_t)unowned, 0u, "bind on unowned (no-handler) vector rejected");
    TEST_ASSERT_EQ((uint64_t)c1, 1u, "bind on owned exclusive vector succeeds");
    TEST_ASSERT_EQ((uint64_t)c2, 1u, "same KINTERRUPT re-bind is idempotent");
    TEST_ASSERT_EQ((uint64_t)c3, 0u, "different KINTERRUPT on a bound vector rejected");
}

/* ---- Section 11: KAPC objects + per-thread APC queues + regions ---------- */

static void apc_noop_normal(void *c, void *a1, void *a2)
{
    (void)c; (void)a1; (void)a2;
}

/* Test: KeInitializeApc field defaults. */
static void test_apc_init_fields(void)
{
    KAPC apc;
    KeInitializeApc(&apc, (void *)0, OriginalApcEnvironment, 0, 0, 0,
                    (uint8_t)ApcKernelMode, (void *)(uintptr_t)0x55);
    TEST_ASSERT_EQ((uint64_t)apc.type, (uint64_t)APC_OBJECT_TYPE, "init: type tag");
    TEST_ASSERT_EQ((uint64_t)apc.size, (uint64_t)sizeof(KAPC), "init: size = sizeof(KAPC)");
    TEST_ASSERT_EQ((uint64_t)apc.inserted, 0u, "init: not inserted");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)apc.normal_context, 0x55u, "init: context stored");
}

/* Test: insert sets the kernel pending flag + inserted; remove clears them and
 * returns 1; a double-remove returns 0. Targets a LOCAL fake thread (isolated;
 * the queue ops touch only state/apc_lock/apc_state). */
static void test_apc_insert_remove(void)
{
    struct thread fake;
    KAPC apc;
    int r_ins, r_rm, r_rm2;
    uint32_t pend_after, ins_after;
    fake.state = THREAD_READY;
    fake.apc_lock.flag = 0;
    apc_thread_init(&fake.apc_state, (void *)0);
    KeInitializeApc(&apc, &fake, OriginalApcEnvironment, 0, 0,
                    apc_noop_normal, (uint8_t)ApcKernelMode, (void *)0);
    r_ins      = KeInsertQueueApc(&apc, (void *)1, (void *)2, 0);
    pend_after = fake.apc_state.kernel_apc_pending;
    ins_after  = apc.inserted;
    r_rm       = KeRemoveQueueApc(&apc);
    r_rm2      = KeRemoveQueueApc(&apc);
    TEST_ASSERT_EQ((uint64_t)r_ins, 1u, "KeInsertQueueApc returns 1");
    TEST_ASSERT_EQ((uint64_t)pend_after, 1u, "kernel_apc_pending set on insert");
    TEST_ASSERT_EQ((uint64_t)ins_after, 1u, "apc.inserted set");
    TEST_ASSERT_EQ((uint64_t)r_rm, 1u, "KeRemoveQueueApc returns 1");
    TEST_ASSERT_EQ((uint64_t)apc.inserted, 0u, "apc.inserted cleared on remove");
    TEST_ASSERT_EQ((uint64_t)fake.apc_state.kernel_apc_pending, 0u, "pending cleared (queue empty)");
    TEST_ASSERT_EQ((uint64_t)r_rm2, 0u, "double-remove returns 0");
}

/* Test: insert to an exiting (THREAD_DEAD) thread is rejected. */
static void test_apc_insert_to_dead_rejected(void)
{
    struct thread fake;
    KAPC apc;
    int r;
    fake.state = THREAD_DEAD;
    fake.apc_lock.flag = 0;
    apc_thread_init(&fake.apc_state, (void *)0);
    KeInitializeApc(&apc, &fake, OriginalApcEnvironment, 0, 0,
                    apc_noop_normal, (uint8_t)ApcKernelMode, (void *)0);
    r = KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    TEST_ASSERT_EQ((uint64_t)r, 0u, "insert to THREAD_DEAD rejected");
    TEST_ASSERT_EQ((uint64_t)apc.inserted, 0u, "not inserted on DEAD reject");
}

/* Test: critical/guarded region counter semantics (on thread_current()).
 * critical -> APCs disabled but not ALL; guarded -> ALL disabled; balanced
 * enter/leave re-enables. */
static void test_apc_regions(void)
{
    int crit, all_crit, guard, all_guard, after;
    KeEnterCriticalRegion();
    crit     = KeAreApcsDisabled();
    all_crit = KeAreAllApcsDisabled();
    KeLeaveCriticalRegion();
    KeEnterGuardedRegion();
    guard     = KeAreApcsDisabled();
    all_guard = KeAreAllApcsDisabled();
    KeLeaveGuardedRegion();
    after = KeAreApcsDisabled();
    TEST_ASSERT_EQ((uint64_t)crit, 1u, "critical region: APCs disabled");
    TEST_ASSERT_EQ((uint64_t)all_crit, 0u, "critical region: NOT all disabled");
    TEST_ASSERT_EQ((uint64_t)guard, 1u, "guarded region: APCs disabled");
    TEST_ASSERT_EQ((uint64_t)all_guard, 1u, "guarded region: ALL disabled");
    TEST_ASSERT_EQ((uint64_t)after, 0u, "balanced regions: APCs re-enabled");
}

/* ---- Section 12: KiDeliverApc kernel-mode delivery + rundown ------------- */

static volatile int   s_apc_kflag;   /* KernelRoutine ran */
static volatile int   s_apc_nflag;   /* NormalRoutine ran */
static volatile int   s_apc_rflag;   /* RundownRoutine ran */
static volatile KIRQL s_apc_kirql;   /* IRQL observed inside KernelRoutine */
static volatile KIRQL s_apc_nirql;   /* IRQL observed inside NormalRoutine */

static void apc_kroutine(KAPC *a, void **nr, void **nc, void **s1, void **s2)
{
    (void)a; (void)nr; (void)nc; (void)s1; (void)s2;
    s_apc_kirql = KeGetCurrentIrql();
    s_apc_kflag++;
}
static void apc_nroutine(void *c, void *a1, void *a2)
{
    (void)c; (void)a1; (void)a2;
    s_apc_nirql = KeGetCurrentIrql();
    s_apc_nflag++;
}
static void apc_rroutine(KAPC *a) { (void)a; s_apc_rflag++; }

/* Test: a normal kernel APC queued to the current thread is delivered by
 * KiDeliverApc -- KernelRoutine then NormalRoutine run, pending + in-progress
 * clear, the delivery counter advances. Runs on thread_current() (the engine
 * resolves the target itself). */
static void test_apc_deliver_kernel_normal(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    uint64_t before, after;
    s_apc_kflag = s_apc_nflag = 0;
    apc_delivery_stats(&before, 0);
    KeInitializeApc(&apc, me, OriginalApcEnvironment, apc_kroutine, 0,
                    apc_nroutine, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    apc_delivery_stats(&after, 0);
    TEST_ASSERT_EQ((uint64_t)s_apc_kflag, 1u, "KernelRoutine ran once");
    TEST_ASSERT_EQ((uint64_t)s_apc_nflag, 1u, "NormalRoutine ran once");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "pending cleared after delivery");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_in_progress, 0u, "in-progress cleared after delivery");
    TEST_ASSERT_EQ(after - before, 1u, "kernel delivery counter +1");
    TEST_ASSERT_EQ((uint64_t)s_apc_kirql, (uint64_t)APC_LEVEL, "KernelRoutine ran at APC_LEVEL");
    TEST_ASSERT_EQ((uint64_t)s_apc_nirql, (uint64_t)PASSIVE_LEVEL, "NormalRoutine ran at PASSIVE_LEVEL");
}

/* Test: a special kernel APC IS delivered through the real KeLowerIrql path even
 * while inside a critical region (critical blocks only normal APCs). Exercises
 * the KeLowerIrql delivery gate, not just a direct KiDeliverApc call. */
static void test_apc_deliver_special_via_lower_in_critical(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    KIRQL old;
    s_apc_kflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, apc_kroutine, 0,
                    (PKNORMAL_ROUTINE)0, (uint8_t)ApcKernelMode, (void *)0);
    KeRaiseIrql(APC_LEVEL, &old);
    KeEnterCriticalRegion();
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeLowerIrql(PASSIVE_LEVEL);     /* crosses below APC -> delivers special APC */
    KeLeaveCriticalRegion();
    TEST_ASSERT_EQ((uint64_t)s_apc_kflag, 1u, "special APC delivered via KeLowerIrql in critical region");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "pending cleared after lower-path delivery");
}

/* Test: a special kernel APC (NormalRoutine NULL) runs only its KernelRoutine. */
static void test_apc_deliver_special_kernel(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    s_apc_kflag = s_apc_nflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, apc_kroutine, 0,
                    (PKNORMAL_ROUTINE)0, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    TEST_ASSERT_EQ((uint64_t)s_apc_kflag, 1u, "special: KernelRoutine ran");
    TEST_ASSERT_EQ((uint64_t)s_apc_nflag, 0u, "special: no NormalRoutine");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "special: pending cleared");
}

/* Test: a critical region suppresses normal kernel APC delivery; leaving the
 * region and re-delivering runs it. */
static void test_apc_deliver_critical_suppressed(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    int delivered_in_region;
    s_apc_nflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, 0, 0,
                    apc_nroutine, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeEnterCriticalRegion();
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    delivered_in_region = s_apc_nflag;
    KeLeaveCriticalRegion();
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    TEST_ASSERT_EQ((uint64_t)delivered_in_region, 0u, "critical region suppresses normal APC");
    TEST_ASSERT_EQ((uint64_t)s_apc_nflag, 1u, "delivered after leaving critical region");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "pending cleared after delivery");
}

/* Test: a guarded region suppresses even SPECIAL kernel APCs (special_apc_disable
 * blocks all classes), unlike a critical region which blocks only normal APCs. */
static void test_apc_deliver_guarded_suppresses_special(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    int delivered_in_region;
    s_apc_kflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, apc_kroutine, 0,
                    (PKNORMAL_ROUTINE)0, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeEnterGuardedRegion();
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    delivered_in_region = s_apc_kflag;
    KeLeaveGuardedRegion();
    KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    TEST_ASSERT_EQ((uint64_t)delivered_in_region, 0u, "guarded region suppresses special APC");
    TEST_ASSERT_EQ((uint64_t)s_apc_kflag, 1u, "special APC delivered after leaving guarded region");
}

/* Test: KeLeaveCriticalRegion delivers a deferred normal kernel APC WITHOUT a
 * manual KiDeliverApc call (NT semantics: leaving the region drains it). */
static void test_apc_leave_critical_delivers(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    s_apc_nflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, 0, 0,
                    apc_nroutine, (uint8_t)ApcKernelMode, (void *)0);
    KeEnterCriticalRegion();
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeLeaveCriticalRegion();            /* must deliver -- no manual KiDeliverApc */
    TEST_ASSERT_EQ((uint64_t)s_apc_nflag, 1u, "KeLeaveCriticalRegion delivers deferred normal APC");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "pending cleared by leave-delivery");
}

/* Test: KeLeaveGuardedRegion delivers a deferred special kernel APC. */
static void test_apc_leave_guarded_delivers_special(void)
{
    struct thread *me = thread_current();
    KAPC apc;
    s_apc_kflag = 0;
    KeInitializeApc(&apc, me, OriginalApcEnvironment, apc_kroutine, 0,
                    (PKNORMAL_ROUTINE)0, (uint8_t)ApcKernelMode, (void *)0);
    KeEnterGuardedRegion();
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeLeaveGuardedRegion();             /* must deliver -- no manual KiDeliverApc */
    TEST_ASSERT_EQ((uint64_t)s_apc_kflag, 1u, "KeLeaveGuardedRegion delivers deferred special APC");
    TEST_ASSERT_EQ((uint64_t)me->apc_state.kernel_apc_pending, 0u, "pending cleared by leave-delivery");
}

/* Test: apc_rundown_thread runs RundownRoutine for a still-queued APC on an
 * exiting thread and empties the queue. Uses a local fake thread. */
static void test_apc_rundown_runs(void)
{
    struct thread fake;
    KAPC apc;
    s_apc_rflag = 0;
    fake.state = THREAD_READY;
    fake.apc_lock.flag = 0;
    apc_thread_init(&fake.apc_state, (void *)0);
    KeInitializeApc(&apc, &fake, OriginalApcEnvironment, 0, apc_rroutine,
                    apc_noop_normal, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    fake.state = THREAD_DEAD;            /* caller publishes DEAD before rundown */
    apc_rundown_thread(&fake);
    TEST_ASSERT_EQ((uint64_t)s_apc_rflag, 1u, "RundownRoutine ran for queued APC");
    TEST_ASSERT_EQ((uint64_t)apc.inserted, 0u, "APC inserted flag cleared by rundown");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)fake.apc_state.apc_list_head[ApcKernelMode], 0u,
                   "kernel queue emptied by rundown");
    TEST_ASSERT_EQ((uint64_t)fake.apc_state.kernel_apc_pending, 0u, "pending cleared by rundown");
}

/* ---- Section 13: IRQL violation traps + telemetry ----------------------- */

/* Test: IRQL_REQUIRE_AT_MOST passes at/below the level, counts a violation
 * above it (per-CPU irql_violations). */
static void test_irql_require_at_most(void)
{
    TEST_KLOG_EXPECT("irql", "max allowed 1, from 0xffffffff");
    struct per_cpu_data *c = smp_this_cpu();
    uint32_t v0 = c->irql_violations;
    KIRQL old;
    IRQL_REQUIRE_AT_MOST(APC_LEVEL);            /* at PASSIVE -- satisfied */
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 0u, "AT_MOST satisfied: no violation");
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    IRQL_REQUIRE_AT_MOST(APC_LEVEL);            /* at DISPATCH -- violated */
    KeLowerIrql(old);
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 1u, "AT_MOST violated at DISPATCH: +1");
}

/* Test: IRQL_REQUIRE_AT_LEAST counts a violation below the level, passes at it. */
static void test_irql_require_at_least(void)
{
    TEST_KLOG_EXPECT("irql", "min required 2, from 0xffffffff");
    struct per_cpu_data *c = smp_this_cpu();
    uint32_t v0 = c->irql_violations;
    KIRQL old;
    IRQL_REQUIRE_AT_LEAST(DISPATCH_LEVEL);      /* at PASSIVE -- violated */
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 1u, "AT_LEAST violated at PASSIVE: +1");
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    uint32_t v1 = c->irql_violations;
    IRQL_REQUIRE_AT_LEAST(DISPATCH_LEVEL);      /* at DISPATCH -- satisfied */
    KeLowerIrql(old);
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v1), 0u, "AT_LEAST satisfied at DISPATCH");
}

/* Test: KeLowerIrqlForced lowers to the target and bumps the forced-lower
 * counter (not the violation counter). */
static void test_irql_forced_lower(void)
{
    struct per_cpu_data *c = smp_this_cpu();
    uint32_t f0 = c->irql_forced_lowers, v0 = c->irql_violations;
    KIRQL old;
    KeRaiseIrql(DISPATCH_LEVEL, &old);          /* now at DISPATCH (old = PASSIVE) */
    KeLowerIrqlForced(PASSIVE_LEVEL, "test");   /* unbalanced forced lower */
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)PASSIVE_LEVEL, "forced lower reached PASSIVE");
    TEST_ASSERT_EQ((uint64_t)(c->irql_forced_lowers - f0), 1u, "forced-lower counter +1");
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 0u, "forced lower is not a violation");
}

/* Test: irql_store is what KeGetCurrentIrql reads, and a software-only level move
 * through it counts neither as a violation nor as a forced lower. */
static void test_irql_store_is_the_visible_level(void)
{
    struct per_cpu_data *c = smp_this_cpu();
    uint32_t f0 = c->irql_forced_lowers, v0 = c->irql_violations;
    KIRQL entry = KeGetCurrentIrql();
    irql_store(c, APC_LEVEL);
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)APC_LEVEL, "store is visible");
    irql_store(c, entry);
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)entry, "store restores entry level");
    TEST_ASSERT_EQ((uint64_t)(c->irql_forced_lowers - f0), 0u, "store is not a forced lower");
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 0u, "store is not a violation");
}

/* Test: a forced "lower" to a HIGHER level is rejected (counted as a violation,
 * not performed, not counted as a forced lower). */
static void test_irql_forced_lower_rejects_raise(void)
{
    TEST_KLOG_EXPECT("irql", "KeLowerIrqlForced(test-bad)");
    struct per_cpu_data *c = smp_this_cpu();
    uint32_t v0 = c->irql_violations, f0 = c->irql_forced_lowers;
    KeLowerIrqlForced(DISPATCH_LEVEL, "test-bad");   /* at PASSIVE -- a raise */
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)PASSIVE_LEVEL, "rejected raise: still PASSIVE");
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 1u, "rejected raise counted as violation");
    TEST_ASSERT_EQ((uint64_t)(c->irql_forced_lowers - f0), 0u, "rejected raise NOT a forced lower");
}

/* Test: KeRaiseIrql(new<cur) and KeLowerIrql(old>cur) monotonic mismatches are
 * counted as violations (telemetry mode -- they clamp, do not trap). */
static void test_irql_monotonic_violation_counted(void)
{
    struct per_cpu_data *c = smp_this_cpu();
    char want_raise[KLOG_WATCH_TEXT_MAX], want_lower[KLOG_WATCH_TEXT_MAX];
    /* Exactly the two transitions provoked below, on this CPU: a violation
     * another CPU reports meanwhile is not this suite's and must fail it. */
    snprintf(want_raise, sizeof(want_raise), "KeRaiseIrql violation: CPU %u attempted lower %u -> %u",
             (uint64_t)c->cpu_id, (uint64_t)DISPATCH_LEVEL, (uint64_t)PASSIVE_LEVEL);
    snprintf(want_lower, sizeof(want_lower), "KeLowerIrql violation: CPU %u attempted raise %u -> %u",
             (uint64_t)c->cpu_id, (uint64_t)PASSIVE_LEVEL, (uint64_t)DISPATCH_LEVEL);
    TEST_KLOG_EXPECT("irql", want_raise);
    TEST_KLOG_EXPECT("irql", want_lower);
    KIRQL old, dummy;
    KeRaiseIrql(DISPATCH_LEVEL, &old);              /* now DISPATCH (old = PASSIVE) */
    uint32_t v0 = c->irql_violations;
    KeRaiseIrql(PASSIVE_LEVEL, &dummy);             /* new < cur -> violation, clamps */
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v0), 1u, "KeRaiseIrql lower attempt counted");
    KeLowerIrql(old);                               /* back to PASSIVE */
    uint32_t v1 = c->irql_violations;
    KeLowerIrql(DISPATCH_LEVEL);                    /* old > cur -> violation, clamps */
    TEST_ASSERT_EQ((uint64_t)(c->irql_violations - v1), 1u, "KeLowerIrql raise attempt counted");
    TEST_ASSERT_EQ((uint64_t)KeGetCurrentIrql(), (uint64_t)PASSIVE_LEVEL, "stayed at PASSIVE (clamped)");
}

/* ---- Section 14: DPC/APC fairness budget + watchdog --------------------- */

/* Test: kernel_apc_depth tracks insert/remove/rundown (the APC starvation
 * watchdog's lock-free read source). Local fake thread. */
static void test_apc_kernel_depth(void)
{
    struct thread fake;
    KAPC a1, a2;
    fake.state = THREAD_READY;
    fake.apc_lock.flag = 0;
    apc_thread_init(&fake.apc_state, (void *)0);
    KeInitializeApc(&a1, &fake, OriginalApcEnvironment, 0, 0,
                    apc_noop_normal, (uint8_t)ApcKernelMode, (void *)0);
    KeInitializeApc(&a2, &fake, OriginalApcEnvironment, 0, 0,
                    apc_noop_normal, (uint8_t)ApcKernelMode, (void *)0);
    KeInsertQueueApc(&a1, (void *)0, (void *)0, 0);
    KeInsertQueueApc(&a2, (void *)0, (void *)0, 0);
    TEST_ASSERT_EQ((uint64_t)fake.apc_state.kernel_apc_depth, 2u, "depth 2 after 2 kernel inserts");
    KeRemoveQueueApc(&a1);
    TEST_ASSERT_EQ((uint64_t)fake.apc_state.kernel_apc_depth, 1u, "depth 1 after one remove");
    fake.state = THREAD_DEAD;
    apc_rundown_thread(&fake);
    TEST_ASSERT_EQ((uint64_t)fake.apc_state.kernel_apc_depth, 0u, "depth 0 after rundown");
}

/* The clock may refuse the TSC long after dpc_init(): the 100 us limit goes with it. */
static void test_dpc_watchdog_limit_follows_clock(void)
{
    int had = mono_clock_source_stopped(MONO_SRC_TSC);
    uint64_t hz, with, without, untimed;

    mono_clock_test_mark_stopped(MONO_SRC_TSC, 0);
    hz = boot_timing_tsc_freq();
    with = dpc_watchdog_threshold(1);
    untimed = dpc_watchdog_threshold(0);
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
    without = dpc_watchdog_threshold(1);
    mono_clock_test_mark_stopped(MONO_SRC_TSC, had);
    TEST_ASSERT_EQ(with, hz / 1000000u * DPC_WATCHDOG_SINGLE_DPC_US, "a DPC is timed at the TSC's rate");
    TEST_ASSERT_EQ(untimed, 0u, "a CPU without RDTSCP times none");
    TEST_ASSERT_EQ(without, 0u, "a refused TSC times none");
}

/* Test: DPC watchdog strict-mode toggle (default off). */
static void test_dpc_watchdog_strict_toggle(void)
{
    int saved = dpc_watchdog_strict_enabled();
    dpc_watchdog_set_strict(1);
    TEST_ASSERT_EQ((uint64_t)dpc_watchdog_strict_enabled(), 1u, "strict mode enabled");
    dpc_watchdog_set_strict(0);
    TEST_ASSERT_EQ((uint64_t)dpc_watchdog_strict_enabled(), 0u, "strict mode disabled (default)");
    dpc_watchdog_set_strict(saved);   /* restore */
}

/* Test: the live BSP tick services a slot other than its own. Uses an offline
 * slot so nothing spends or arms it during the test, then waits for real ticks.
 * Before the sweep existed only slot 0 was serviced, so the seeded values stayed. */
static void dpc_wd_test_wait_ticks(uint64_t ticks)
{
    uint64_t start = system_get_ticks();
    uint32_t spins = 0;

    /* Bounded: a stopped tick must fail the assertions, not hang the suite. */
    while (system_get_ticks() - start < ticks && spins++ < 100000u)
        yield();
}

static void test_dpc_watchdog_services_other_slots(void)
{
    uint32_t slot, budget = 0, tick_dpcs = 0;
    int warned = 0, pending = 0;

    for (slot = MAX_CPUS - 1; slot > 0; slot--) {
        if (!smp_cpu_is_online(slot))
            break;
    }
    if (slot == 0) {
        TEST_SKIP("every CPU slot is online, no inert slot to seed");
        return;
    }

    /* Empty bucket: the tick refills it, resets the per-tick state and consumes
     * the pending crossing. */
    dpc_watchdog_test_seed(slot, 0, 5, 1, 1);
    dpc_wd_test_wait_ticks(4);
    dpc_watchdog_test_read(slot, &budget, &tick_dpcs, &warned, &pending);
    TEST_ASSERT(budget >= DPC_BUDGET_PER_TICK, "other slot's budget refilled by the tick");
    TEST_ASSERT_EQ((uint64_t)tick_dpcs, 0u, "other slot's per-tick count reset");
    TEST_ASSERT_EQ((uint64_t)warned, 0u, "other slot's over-budget latch reset");
    TEST_ASSERT_EQ((uint64_t)pending, 0u, "other slot's depth crossing consumed");

    /* The bucket saturates at the cap rather than growing without bound. */
    dpc_watchdog_test_seed(slot, DPC_BUDGET_CARRYOVER_MAX - 1u, 0, 0, 0);
    dpc_wd_test_wait_ticks(4);
    dpc_watchdog_test_read(slot, &budget, &tick_dpcs, &warned, &pending);
    TEST_ASSERT_EQ((uint64_t)budget, (uint64_t)DPC_BUDGET_CARRYOVER_MAX,
                   "other slot's budget saturates at the carry-over cap");
}

/* Test: tokens and the warning latch move together. Exhaustion warns once per
 * refill, and a refill both restores tokens and re-arms the warning. They live
 * in one word because as two fields a stale "bucket empty" read could claim the
 * new tick's latch across a refill. */
static void test_dpc_watchdog_budget_word(void)
{
    uint32_t word = 0, i;

    TEST_ASSERT_EQ((uint64_t)dpc_watchdog_test_spend(&word), 1u, "first empty spend warns");
    TEST_ASSERT_EQ((uint64_t)dpc_watchdog_test_spend(&word), 0u, "second empty spend is latched");

    dpc_watchdog_test_refill(&word);
    TEST_ASSERT_EQ((uint64_t)word, (uint64_t)DPC_BUDGET_PER_TICK,
                   "refill restores tokens and clears the latch");
    for (i = 0; i < DPC_BUDGET_PER_TICK; i++)
        TEST_ASSERT_EQ((uint64_t)dpc_watchdog_test_spend(&word), 0u, "spend with tokens is silent");
    TEST_ASSERT_EQ((uint64_t)dpc_watchdog_test_spend(&word), 1u, "refilled bucket warns again when empty");

    for (i = 0; i < 4; i++)
        dpc_watchdog_test_refill(&word);
    TEST_ASSERT_EQ((uint64_t)word, (uint64_t)DPC_BUDGET_CARRYOVER_MAX, "refill saturates at the cap");
}

/* ---- Remote-target DPC on an idle AP ------------------------------------- */

static volatile uint32_t s_rdpc_runs, s_rdpc_cpu, s_rdpc_irql, s_rdpc_if;
static volatile uint32_t s_rdpc_active, s_rdpc_max_active, s_rdpc_hold, s_rdpc_hold_expired;

static void rdpc_routine(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    uint64_t flags = local_irq_save();
    uint32_t active = __atomic_add_fetch(&s_rdpc_active, 1u, __ATOMIC_ACQ_REL);
    uint32_t spins = 0;

    local_irq_restore(flags);
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    s_rdpc_if = (flags & 0x200u) ? 1u : 0u;
    s_rdpc_cpu = smp_this_cpu()->cpu_id;
    s_rdpc_irql = KeGetCurrentIrql();
    if (active > s_rdpc_max_active)
        s_rdpc_max_active = active;
    while (__atomic_load_n(&s_rdpc_hold, __ATOMIC_ACQUIRE)) {
        if (spins++ >= 200000000u) {
            s_rdpc_hold_expired = 1;
            break;
        }
        __asm__ volatile("pause");
    }
    __atomic_sub_fetch(&s_rdpc_active, 1u, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&s_rdpc_runs, 1u, __ATOMIC_ACQ_REL);
}

static int rdpc_wait_runs(uint32_t want)
{
    uint64_t start = system_get_ticks();
    uint32_t spins = 0;

    /* Half a second is many ticks: the wake is immediate and the retry per-tick. */
    while (__atomic_load_n(&s_rdpc_runs, __ATOMIC_ACQUIRE) < want &&
           system_get_ticks() - start < 500u && spins++ < 1000000u)
        yield();
    return __atomic_load_n(&s_rdpc_runs, __ATOMIC_ACQUIRE) >= want;
}

/* Kernel routine for the APC-ownership test: records which CPU delivered it. */
static volatile uint32_t s_rapc_runs, s_rapc_cpu;
static void rapc_kernel_routine(struct _KAPC *apc, void **normal, void **ctx,
                                void **a1, void **a2)
{
    (void)apc; (void)normal; (void)ctx; (void)a1; (void)a2;
    s_rapc_cpu = smp_this_cpu()->cpu_id;
    __atomic_add_fetch(&s_rapc_runs, 1u, __ATOMIC_ACQ_REL);
}

/* Test: an AP finishing a DPC does not take the BSP thread's pending APC. The
 * AP's lower to PASSIVE_LEVEL resolves thread_current() to the BSP's thread, so
 * without the BSP-only gate in irql_lower_deliver the APC ran on the AP. */
static void test_dpc_on_ap_leaves_bsp_apc_alone(void)
{
    static KDPC dpc;
    static KAPC apc;
    uint32_t me = smp_this_cpu()->cpu_id, slot;
    uint32_t spins = 0;
    uint32_t apc_runs_during_dpc;
    struct per_cpu_data *target;
    int fence_valid = 0;
    KIRQL old;

    for (slot = 1; slot < MAX_CPUS; slot++) {
        if (slot != me && smp_cpu_is_online(slot))
            break;
    }
    if (slot == MAX_CPUS) {
        TEST_SKIP("no second online CPU to target");
        return;
    }

    s_rdpc_runs = 0;
    s_rdpc_hold = 0;
    s_rapc_runs = 0;
    s_rapc_cpu = MAX_CPUS;
    KeInitializeDpc(&dpc, rdpc_routine, (void *)0);
    KeSetTargetProcessorDpc(&dpc, (uint8_t)slot);
    KeInitializeApc(&apc, thread_current(), OriginalApcEnvironment, rapc_kernel_routine,
                    0, 0, (uint8_t)ApcKernelMode, 0);

    /* APC_LEVEL keeps the APC pending on this thread; a real owner would take it
     * on the lower below. No yield in here: this level must not block. */
    KeRaiseIrql(APC_LEVEL, &old);
    KeInsertQueueApc(&apc, (void *)0, (void *)0, 0);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    while (!__atomic_load_n(&s_rdpc_runs, __ATOMIC_ACQUIRE) && spins++ < 50000000u)
        __asm__ volatile("pause");
    /* Fence: once the AP is back at PASSIVE its first batch has started lowering,
     * so a DPC queued now runs in a LATER batch, which starts only after that
     * lower (and any APC it would deliver) has returned. */
    target = smp_get_cpu(slot);
    for (spins = 0; spins < 50000000u; spins++) {
        if (target && __atomic_load_n(&target->current_irql, __ATOMIC_ACQUIRE) == PASSIVE_LEVEL) {
            fence_valid = 1;
            break;
        }
        __asm__ volatile("pause");
    }
    if (fence_valid)
        KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    for (spins = 0; __atomic_load_n(&s_rdpc_runs, __ATOMIC_ACQUIRE) < 2u && spins < 50000000u; spins++)
        __asm__ volatile("pause");
    apc_runs_during_dpc = __atomic_load_n(&s_rapc_runs, __ATOMIC_ACQUIRE);
    KeLowerIrql(old);

    TEST_ASSERT(fence_valid, "the AP returned to PASSIVE_LEVEL after the DPC");
    TEST_ASSERT_EQ((uint64_t)s_rdpc_runs, 2u, "the DPC and its fence both ran on the AP");
    TEST_ASSERT_EQ((uint64_t)apc_runs_during_dpc, 0u, "the AP did not take this thread's APC");
    TEST_ASSERT_EQ((uint64_t)s_rapc_runs, 1u, "the owner took its APC on the lower");
    TEST_ASSERT_EQ((uint64_t)s_rapc_cpu, (uint64_t)me, "the APC ran on the owner's CPU");
    /* A no-op unless delivery failed: never leave this on the live test thread. */
    KeRemoveQueueApc(&apc);
    KeRemoveQueueDpc(&dpc);
}

/* Test: a DPC targeted at an idle AP runs there, under the DPC contract
 * (DISPATCH_LEVEL, interrupts on), and a second insert while the first callback
 * is running does not nest on it. Before the wake IPI an AP had no drain trigger
 * and the callback never ran. */
static void test_dpc_remote_target_runs_on_idle_ap(void)
{
    static KDPC dpc;
    uint32_t me = smp_this_cpu()->cpu_id, slot;
    uint32_t spins = 0;

    for (slot = 1; slot < MAX_CPUS; slot++) {
        if (slot != me && smp_cpu_is_online(slot))
            break;
    }
    if (slot == MAX_CPUS) {
        TEST_SKIP("no second online CPU to target");
        return;
    }

    s_rdpc_runs = 0;
    s_rdpc_max_active = 0;
    s_rdpc_hold = 0;
    KeInitializeDpc(&dpc, rdpc_routine, (void *)0);
    KeSetTargetProcessorDpc(&dpc, (uint8_t)slot);

    /* Insert with this CPU's interrupts masked: the BSP tick that retries a lost
     * wake cannot run, so a wake taken inside this window came from the insert. */
    {
        uint64_t flags = local_irq_save();
        uint32_t taken = smp_wake_ipi_taken_test(slot);
        int inserted = KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
        int woke;

        while (smp_wake_ipi_taken_test(slot) == taken && spins++ < 50000000u)
            __asm__ volatile("pause");
        /* Read while still masked: restoring lets a pending tick send its retry. */
        woke = smp_wake_ipi_taken_test(slot) != taken;
        local_irq_restore(flags);
        spins = 0;
        TEST_ASSERT_EQ((uint64_t)inserted, 1u, "remote insert queues");
        TEST_ASSERT(woke, "remote insert sends the target a wake IPI");
    }
    if (!rdpc_wait_runs(1)) {
        KeRemoveQueueDpc(&dpc);
        TEST_ASSERT(0, "DPC targeted at an idle AP never ran");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)s_rdpc_cpu, (uint64_t)slot, "callback ran on its target CPU");
    TEST_ASSERT_EQ((uint64_t)s_rdpc_irql, (uint64_t)DISPATCH_LEVEL, "callback ran at DISPATCH_LEVEL");
    TEST_ASSERT_EQ((uint64_t)s_rdpc_if, 1u, "callback ran with interrupts enabled");

    /* Hold a callback open and requeue. A running target needs no wake for that,
     * so none is sent. Then deliver a wake anyway and see it taken with the DPC
     * still queued: a handler that drained would nest the DPC on the held one. */
    s_rdpc_hold_expired = 0;
    __atomic_store_n(&s_rdpc_hold, 1u, __ATOMIC_RELEASE);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
    while (!__atomic_load_n(&s_rdpc_active, __ATOMIC_ACQUIRE) && spins++ < 1000000u)
        yield();
    TEST_ASSERT(__atomic_load_n(&s_rdpc_active, __ATOMIC_ACQUIRE) != 0u, "the callback is being held");
    {
        /* Masked so the BSP tick's retry cannot send inside the sample. */
        uint64_t flags = local_irq_save();
        uint32_t sends = smp_wake_ipi_sends_test(slot);
        uint32_t sends_after;
        uint32_t taken;
        int woke = 0;

        KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
        sends_after = smp_wake_ipi_sends_test(slot);
        local_irq_restore(flags);
        TEST_ASSERT_EQ((uint64_t)sends_after, (uint64_t)sends, "no wake is sent to a CPU running a callback");
        taken = smp_wake_ipi_taken_test(slot);
        for (spins = 0; spins < 1000000u && !woke; spins++) {
            if (smp_wake_ipi_taken_test(slot) != taken)
                woke = 1;
            else if (spins % 1000u == 0u)
                smp_wake_cpu(slot);
            __asm__ volatile("pause");
        }
        TEST_ASSERT(woke, "the held AP takes a wake IPI");
    }
    TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&s_rdpc_runs, __ATOMIC_ACQUIRE), 1u,
                   "the requeued DPC waits for the held one");
    __atomic_store_n(&s_rdpc_hold, 0u, __ATOMIC_RELEASE);
    TEST_ASSERT(rdpc_wait_runs(3), "requeued DPC runs after the first returns");
    TEST_ASSERT_EQ((uint64_t)s_rdpc_hold_expired, 0u, "the hold lasted until it was released");
    TEST_ASSERT_EQ((uint64_t)s_rdpc_max_active, 1u, "callbacks never overlap on the AP");
    KeRemoveQueueDpc(&dpc);
}

/* ---- Section 15: threaded DPC list synchronization ---------------------- */


/* Test: after drain_queue hands a threaded DPC to the threaded list, it is
 * still cancellable -- KeRemoveQueueDpc unlinks it from the threaded list, not
 * just the normal queue -- and it is never LOST either way.
 *
 * Raising to DISPATCH_LEVEL keeps THIS CPU's drain out of the way; it is NOT
 * worker exclusion, because the threaded worker is one all-CPU PASSIVE thread
 * that can pop the node from another CPU. So the outcome of the cancel is a
 * race, and each outcome is asserted on its own terms rather than accepted:
 * if the cancel WON the callback must not have run, and if the worker won the
 * callback must have run. Two earlier shapes of this test were both wrong --
 * the original asserted the cancel always wins (racy, and it read dpc.queued
 * without the owning lock), and the first repair replaced that with
 * `qf_after_handoff == 1 || rm == 0`, which cannot fail at all: KeRemoveQueueDpc
 * returns 0 whenever !dpc->queued (dpc.c:764-765), so the one state that would
 * falsify the disjunction is unreachable by construction. */
static void test_dpc_threaded_remove(void)
{
    extern uint32_t dpc_drain_current_cpu(void);
    KDPC dpc;
    struct dpc_queue_sample s = {0, 0, 0, 0, 0};
    uint32_t my_cpu = smp_this_cpu()->cpu_id;
    KIRQL old;
    int rm, ok = 0, rounds;

    s_threaded_cancel_ran  = 0;
    s_threaded_cancel_irql = 0xFFu;
    KeInitializeThreadedDpc(&dpc, dpc_threaded_cancel_routine, (void *)0);
    /* HEAD-insert so one drain round reaches it: a tail-inserted fixture behind
     * DPC_BATCH_LIMIT unrelated entries never gets handed off at all, and then
     * KeRemoveQueueDpc unlinks it from the NORMAL queue and returns 1 while the
     * callback counter stays 0 -- every assertion below would pass without the
     * threaded-list path being exercised once. */
    KeSetImportanceDpc(&dpc, HighImportance);
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);   /* -> normal queue, queued=1 */
    /* Bounded retry rather than one drain: head insertion makes the fixture the
     * next pop, but nothing stops a later head insert displacing it, and one
     * round runs at most DPC_BATCH_LIMIT callbacks. Retrying costs nothing in
     * the normal case (round 0 breaks) and removes the ambient-depth dependency
     * that a single drain would reintroduce. */
    for (rounds = 0; rounds < DPC_DRAIN_TEST_ROUNDS; rounds++) {
        dpc_drain_current_cpu();                     /* -> threaded list, queued stays 1 */
        ok = dpc_sample_queue(my_cpu, &dpc, &s);     /* proof of WHERE it went */
        if (ok && !s.truncated && !s.occurrences)
            break;
    }
    rm = KeRemoveQueueDpc(&dpc);                      /* find + unlink on the threaded list */
    KeLowerIrql(old);

    /* Cancel lost the race: the worker owns it, so wait for the callback to
     * return before this frame (and the KDPC in it) goes away. */
    if (!rm)
        KeFlushQueuedDpcs();

    /* Interpreting rm at all requires knowing the fixture actually left the
     * normal queue -- otherwise a successful "cancel" proves nothing about the
     * threaded list. Head-insertion makes that the expected case; asserting it
     * stops a concurrent head insert from turning the test vacuous. */
    TEST_ASSERT_EQ((uint64_t)ok, 1u, "post-handoff snapshot taken");
    TEST_ASSERT_EQ((uint64_t)s.truncated, 0u, "post-handoff snapshot walked both lists");
    TEST_ASSERT_EQ((uint64_t)s.occurrences, 0u,
                   "threaded DPC left the NORMAL queue at handoff");
    /* Absence from the normal queue alone would also be satisfied by a hand-off
     * that DROPPED the node. One lock covers both lists, so this pins where it
     * actually went: on the threaded list, or already claimed by the worker. */
    TEST_ASSERT_EQ((uint64_t)(s.threaded_occurrences == 1u || s_threaded_cancel_ran == 1),
                   1u, "threaded DPC is on the threaded list, or already run -- never lost");
    /* And it must never have been run INLINE by the drain: a threaded DPC runs
     * at PASSIVE in the worker, so a callback observed at DISPATCH_LEVEL means
     * the hand-off was skipped entirely. */
    TEST_ASSERT_EQ((uint64_t)(!s_threaded_cancel_ran ||
                              s_threaded_cancel_irql == (uint32_t)PASSIVE_LEVEL),
                   1u, "threaded callback ran at PASSIVE_LEVEL, never inline in the drain");

    if (rm) {
        TEST_ASSERT_EQ((uint64_t)s_threaded_cancel_ran, 0u,
                       "cancelling a threaded-pending DPC stops its callback running");
    } else {
        TEST_ASSERT_EQ((uint64_t)s_threaded_cancel_ran, 1u,
                       "a threaded DPC the worker claimed actually ran (never lost)");
        TEST_ASSERT_EQ((uint64_t)dpc_in_flight_threaded(), 0u,
                       "no threaded callback left in flight after the flush");
    }
    TEST_ASSERT_EQ((uint64_t)dpc.queued, 0u, "queued cleared after threaded cancel or run");
}

/* ---- Section 16: KeFlushQueuedDpcs threaded DPC completion -------------- */

static volatile int s_flush_threaded_ran;
static void dpc_flush_test_routine(KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    s_flush_threaded_ran = 1;
}

/* Test: KeFlushQueuedDpcs waits for a threaded DPC to complete. Hand a threaded
 * DPC to the worker (drain at DISPATCH), then flush at PASSIVE -- after flush
 * returns the callback must have run and no threaded callback may be in flight,
 * so a teardown caller could now free the KDPC/context with no UAF. The worker
 * is a scheduled PASSIVE thread, so this exercises the yield-based flush wait. */
static void test_dpc_flush_threaded(void)
{
    extern uint32_t dpc_drain_current_cpu(void);
    KDPC dpc;
    KIRQL old;

    s_flush_threaded_ran = 0;
    KeInitializeThreadedDpc(&dpc, dpc_flush_test_routine, (void *)0);
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    KeInsertQueueDpc(&dpc, (void *)0, (void *)0);   /* -> normal queue, queued=1 */
    dpc_drain_current_cpu();                         /* -> threaded_q, worker will run it */
    KeLowerIrql(old);                                /* back to PASSIVE */

    KeFlushQueuedDpcs();                             /* must yield-wait for the worker */

    TEST_ASSERT_EQ((uint64_t)s_flush_threaded_ran, 1u,
                   "KeFlushQueuedDpcs waited for the threaded callback to run");
    TEST_ASSERT_EQ((uint64_t)dpc_in_flight_threaded(), 0u,
                   "no threaded callback left in flight after flush");
}

/* Registration */
/* --- Process accounting (process accounting) ------------------------------- *
 * These cover the deterministic surface: the exact ns->FILETIME and tick-quantum
 * arithmetic the accounting code runs, the ring-classification convention, and
 * that the running task's captured CreateTime is a valid value (placeholder or
 * plausible, never garbage). The behavioral accounting (per-tick charge, I/O
 * counters, slot-reuse zeroing) needs a live scheduler + VFS and is validated by
 * serial-log criteria on QEMU / bare metal, not in the WSL test harness. */

/* ns -> FILETIME 100 ns ticks, exactly as ProcessTimes converts kernel/user
 * time. Verifies the relationship between three independently-defined constants
 * (drift in any one is caught) plus a representative and a sub-tick value. */
static void test_acct_filetime_conversion(void)
{
    TEST_ASSERT_EQ(NSEC_PER_SEC / NS_PER_FILETIME_TICK, FILETIME_TICKS_PER_SECOND,
                   "1e9 ns/s / 100 ns-per-tick == FILETIME_TICKS_PER_SECOND");
    TEST_ASSERT_EQ(12345678900ULL / NS_PER_FILETIME_TICK, 123456789ULL,
                   "12345678900 ns -> 123456789 FILETIME ticks");
    TEST_ASSERT_EQ(50ULL / NS_PER_FILETIME_TICK, 0ULL,
                   "50 ns (< 1 tick) -> 0 FILETIME ticks (statistical: may read 0)");
}

/* Statistical tick quantum = NSEC_PER_SEC / live tick freq, as schedule()
 * charges per tick. Verifies the two nominal rates the timer runs at. */
static void test_acct_tick_quantum(void)
{
    TEST_ASSERT_EQ(NSEC_PER_SEC / 100u, 10000000ULL,
                   "100 Hz tick quantum == 10 ms (10,000,000 ns)");
    TEST_ASSERT_EQ(NSEC_PER_SEC / 1000u, 1000000ULL,
                   "1000 Hz tick quantum == 1 ms (1,000,000 ns)");
}

/* Ring classification the tick charge uses: (CS & 3) == 3 -> ring 3 (user_time),
 * else ring 0 (kernel_time). Real GDT code selectors. */
static void test_acct_ring_classification(void)
{
    TEST_ASSERT_EQ((0x08u & 3u), 0u, "kernel CS (0x08, RPL 0) classifies as ring 0");
    TEST_ASSERT_EQ((0x2Bu & 3u), 3u, "user CS (0x2B, RPL 3) classifies as ring 3");
}

/* The running task's captured CreateTime is never a garbage value: it is either
 * the sentinel (created before the wall clock was sourced) or a plausible
 * absolute FILETIME below the upper bound -- i.e. the stable-capture gate never
 * stores a near-1601 underflow or an implausibly large value. */
static void test_acct_current_task_create_time(void)
{
    struct task *t = task_current();
    TEST_ASSERT(t != NULL, "task_current() is valid during the test");
    /* Never a garbage value: placeholder or a plausible absolute FILETIME. */
    TEST_ASSERT(t->create_time_filetime == FILETIME_NOW_PLACEHOLDER ||
                t->create_time_filetime < FILETIME_MAX_PLAUSIBLE,
                "CreateTime is placeholder or a plausible absolute FILETIME");
    /* When the wall clock is sourced from real hardware, accounting init MUST
     * have stamped a real CreateTime -- catches a task (PID 0, a fork child)
     * that skipped task_init_accounting and kept a 1601 sentinel. */
    if (wall_clock_time_sourced())
        TEST_ASSERT(t->create_time_filetime != FILETIME_NOW_PLACEHOLDER,
                    "sourced clock -> current task CreateTime is stamped (not 1601)");
}

/* A caller-owned work item takes no pool node, so it is queued even with the
 * pool empty, and the queue tells its own pool nodes from caller-owned ones (the
 * worker returns only the former to the pool). A static queue with no worker:
 * only the list is exercised. */
static void test_workqueue_enqueue_owned_item(void)
{
    static workqueue_t wq;
    static work_item_t a, b;

    __builtin_memset(&wq, 0, sizeof wq);   /* free_head NULL: the pool is exhausted */
    TEST_ASSERT_EQ(workqueue_enqueue(&wq, (work_fn_t)test_workqueue_enqueue_owned_item, 0), 0,
                   "a pooled enqueue fails with the pool empty");
    TEST_ASSERT_EQ(workqueue_enqueue_item(&wq, &a, (work_fn_t)test_workqueue_enqueue_owned_item, &a), 1,
                   "a caller-owned item is queued regardless");
    TEST_ASSERT_EQ(workqueue_enqueue_item(&wq, &b, (work_fn_t)test_workqueue_enqueue_owned_item, &b), 1,
                   "and a second one");
    TEST_ASSERT(wq.head == &a && wq.tail == &b && a.next == &b, "in FIFO order");
    TEST_ASSERT_EQ(wq.sem_count, 2, "each signals the worker once");
    TEST_ASSERT_EQ(workqueue_item_is_pooled(&wq, &a), 0, "an owned item is not a pool node");
    TEST_ASSERT_EQ(workqueue_item_is_pooled(&wq, &wq.pool[0]), 1, "a pool node is");
    TEST_ASSERT_EQ(workqueue_item_is_pooled(&wq, &wq.pool[WQ_POOL_SIZE - 1]), 1, "up to the last");
    TEST_ASSERT_EQ(workqueue_enqueue_item(&wq, &wq.pool[0], (work_fn_t)test_workqueue_enqueue_owned_item, 0), 0,
                   "a pool node cannot be queued as caller-owned");
    TEST_ASSERT_EQ(workqueue_enqueue_item(&wq, (work_item_t *)0, (work_fn_t)test_workqueue_enqueue_owned_item, 0), 0,
                   "nor a NULL item");
}

/* ============================================================================
 * 40-Level O(1) Priority Run-Queue Tests
 * ============================================================================ */

static void test_sched_rq_priority_order_and_fifo(void)
{
    run_queue_t rq;
    struct thread t0, t5, tu1, tu2, t39;
    struct thread *out;

    rq_init(&rq, 0);
    memset(&t0, 0, sizeof(t0));
    memset(&t5, 0, sizeof(t5));
    memset(&tu1, 0, sizeof(tu1));
    memset(&tu2, 0, sizeof(tu2));
    memset(&t39, 0, sizeof(t39));

    t0.state = THREAD_READY;  t0.sched_prio = (uint8_t)SCHED_PRIO_HIGHEST;
    t5.state = THREAD_READY;  t5.sched_prio = (uint8_t)SCHED_PRIO_KERNEL;
    tu1.state = THREAD_READY; tu1.sched_prio = (uint8_t)SCHED_PRIO_USER;
    tu2.state = THREAD_READY; tu2.sched_prio = (uint8_t)SCHED_PRIO_USER;
    t39.state = THREAD_READY; t39.sched_prio = (uint8_t)SCHED_PRIO_IDLE;

    TEST_ASSERT_EQ(rq_enqueue(&rq, &t39), 1, "enqueue idle (39)");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &tu1), 1, "enqueue user 1 (20)");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &t5),  1, "enqueue kernel (5)");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &tu2), 1, "enqueue user 2 (20)");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &t0),  1, "enqueue highest (0)");

    TEST_ASSERT_EQ(rq.bitmap,
                   (1ULL << 0) | (1ULL << 5) | (1ULL << 20) | (1ULL << 39),
                   "bitmap reflects all occupied levels");
    TEST_ASSERT_EQ(rq.count, 5u, "rq count matches 5 enqueued threads");
    TEST_ASSERT_EQ(rq_verify_invariants(&rq), 0, "rq invariants hold after enqueue");

    out = rq_dequeue(&rq);
    TEST_ASSERT(out == &t0, "bsf selects priority 0 first");
    TEST_ASSERT_EQ((rq.bitmap & (1ULL << 0)), 0ULL, "bit 0 cleared when empty");

    out = rq_dequeue(&rq);
    TEST_ASSERT(out == &t5, "bsf selects priority 5 second");
    TEST_ASSERT_EQ((rq.bitmap & (1ULL << 5)), 0ULL, "bit 5 cleared when empty");

    out = rq_dequeue(&rq);
    TEST_ASSERT(out == &tu1, "FIFO returns first user thread at priority 20");
    TEST_ASSERT((rq.bitmap & (1ULL << 20)) != 0ULL, "bit 20 stays set while tu2 queued");

    out = rq_dequeue(&rq);
    TEST_ASSERT(out == &tu2, "FIFO returns second user thread at priority 20");
    TEST_ASSERT_EQ((rq.bitmap & (1ULL << 20)), 0ULL, "bit 20 cleared when empty");

    out = rq_dequeue(&rq);
    TEST_ASSERT(out == &t39, "bsf selects idle priority 39 last");
    TEST_ASSERT_EQ(rq.bitmap, 0ULL, "bitmap zero when run queue empty");
    TEST_ASSERT_EQ(rq.count, 0u, "count zero when run queue empty");
    TEST_ASSERT(rq_dequeue(&rq) == NULL, "dequeue on empty rq returns NULL");
    TEST_ASSERT_EQ(rq_verify_invariants(&rq), 0, "rq invariants hold when empty");
}

static void test_sched_rq_remove_and_guards(void)
{
    run_queue_t rq;
    struct thread a, b, c, dead, bad;

    rq_init(&rq, 0);
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));
    memset(&dead, 0, sizeof(dead));
    memset(&bad, 0, sizeof(bad));

    a.state = THREAD_READY; a.sched_prio = 10;
    b.state = THREAD_READY; b.sched_prio = 10;
    c.state = THREAD_READY; c.sched_prio = 10;
    dead.state = THREAD_DEAD; dead.sched_prio = 10;
    bad.state = THREAD_READY; bad.sched_prio = (uint8_t)SCHED_PRIO_LEVELS;

    TEST_ASSERT_EQ(rq_enqueue(&rq, &dead), 0, "THREAD_DEAD rejected");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &bad),  0, "out-of-range priority rejected");

    TEST_ASSERT_EQ(rq_enqueue(&rq, &a), 1, "enqueue a");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &b), 1, "enqueue b");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &c), 1, "enqueue c");
    TEST_ASSERT_EQ(rq_enqueue(&rq, &b), 0, "double-enqueue b is idempotent");
    TEST_ASSERT_EQ(rq.count, 3u, "count stays 3 after duplicate enqueue");

    TEST_ASSERT_EQ(rq_remove(&rq, &b), 1, "O(1) middle remove of b succeeds");
    TEST_ASSERT_EQ(b.rq_queued, 0u, "b marked not queued after remove");
    TEST_ASSERT_EQ(rq_remove(&rq, &b), 0, "second remove of b returns 0");
    TEST_ASSERT_EQ(rq_verify_invariants(&rq), 0, "invariants hold after middle unlink");

    TEST_ASSERT(rq_dequeue(&rq) == &a, "dequeue a");
    TEST_ASSERT(rq_dequeue(&rq) == &c, "dequeue c (b skipped)");
    TEST_ASSERT_EQ(rq.bitmap, 0ULL, "bitmap cleared after draining remaining nodes");
    TEST_ASSERT_EQ(rq_verify_invariants(&rq), 0, "invariants hold after drain");
}

static void test_sched_prio_validation_and_mapping(void)
{
    uint32_t nt;
    uint8_t sp;

    for (nt = 0; nt < THREAD_PRIO_REALTIME; nt++) {
        TEST_ASSERT(sched_prio_from_nt(nt) > sched_prio_from_nt(nt + 1),
                    "NT-to-sched mapping is strictly decreasing across all 32 levels");
    }
    for (sp = 0; sp + 1 < SCHED_PRIO_LEVELS; sp++) {
        TEST_ASSERT(sched_prio_to_nt(sp) >= sched_prio_to_nt(sp + 1),
                    "sched-to-NT mapping is monotonically non-increasing");
    }

    TEST_ASSERT_EQ(sched_prio_from_nt(THREAD_PRIO_REALTIME), (uint8_t)SCHED_PRIO_HIGHEST,
                   "NT REALTIME maps to sched 0");
    TEST_ASSERT_EQ(sched_prio_from_nt(sched_prio_to_nt((uint8_t)SCHED_PRIO_KERNEL)),
                   (uint8_t)SCHED_PRIO_KERNEL,
                   "kernel default round-trips through NT mirror");
    TEST_ASSERT_EQ(sched_prio_from_nt(sched_prio_to_nt((uint8_t)SCHED_PRIO_USER)),
                   (uint8_t)SCHED_PRIO_USER,
                   "user default round-trips through NT mirror");
    TEST_ASSERT_EQ(sched_prio_from_nt(sched_prio_to_nt((uint8_t)SCHED_PRIO_IDLE)),
                   (uint8_t)SCHED_PRIO_IDLE,
                   "idle default round-trips through NT mirror");
    TEST_ASSERT_EQ(sched_prio_from_nt(THREAD_PRIO_NORMAL), (uint8_t)SCHED_PRIO_USER,
                   "NT NORMAL maps to user default 20");
    TEST_ASSERT_EQ(sched_prio_from_nt(THREAD_PRIO_IDLE), (uint8_t)SCHED_PRIO_IDLE,
                   "NT IDLE maps to idle 39");

    TEST_ASSERT_EQ(sched_set_thread_priority(0, 0, SCHED_PRIO_LEVELS), -1,
                   "sched_set_thread_priority rejects prio 40");
    TEST_ASSERT_EQ(sched_set_thread_priority(0, 0, 0xFFFFFFFFu), -1,
                   "sched_set_thread_priority rejects UINT32_MAX");
    TEST_ASSERT_EQ(sched_set_thread_priority(TASK_MAX + 5u, 0, 10u), -1,
                   "sched_set_thread_priority rejects invalid PID");

    /* Standalone queue isolation + foreign-queue rejection: reprioritizing on
     * an isolated queue must update only that queue, and rq_requeue_priority_on
     * targeting a different queue must fail without mutating either queue. */
    {
        run_queue_t iso, foreign;
        struct thread t_iso;
        uint32_t live_before = sched_rq_dispatch_target()->count;

        rq_init(&iso, 0);
        rq_init(&foreign, 1);
        memset(&t_iso, 0, sizeof(t_iso));
        t_iso.state = THREAD_READY;
        t_iso.sched_prio = 25;
        TEST_ASSERT_EQ(rq_enqueue(&iso, &t_iso), 1, "enqueue on standalone rq");
        TEST_ASSERT_EQ(rq_requeue_priority_on(&foreign, &t_iso, 2), -1,
                       "rq_requeue_priority_on rejects foreign queue");
        TEST_ASSERT_EQ(t_iso.sched_prio, 25u, "foreign failure leaves sched_prio intact");
        TEST_ASSERT_EQ(t_iso.rq_owner, &iso, "foreign failure leaves rq_owner intact");
        TEST_ASSERT_EQ(rq_verify_invariants(&iso), 0, "iso invariants intact after foreign reject");
        TEST_ASSERT_EQ(rq_verify_invariants(&foreign), 0, "foreign invariants intact");

        TEST_ASSERT_EQ(rq_requeue_priority(&t_iso, 4), 0, "requeue on standalone rq");
        TEST_ASSERT_EQ(t_iso.rq_owner, &iso, "standalone rq_owner preserved");
        TEST_ASSERT_EQ(t_iso.rq_prio, 4u, "standalone rq_prio moved to 4");
        TEST_ASSERT_EQ(iso.bitmap, (1ULL << 4), "standalone bitmap updated to bit 4");
        TEST_ASSERT_EQ(rq_verify_invariants(&iso), 0, "standalone rq invariants hold");
        TEST_ASSERT_EQ(sched_rq_dispatch_target()->count, live_before,
                       "live dispatch rq untouched by standalone reprioritization");
        TEST_ASSERT(rq_dequeue(&iso) == &t_iso, "dequeue from standalone rq");
    }

    /* Dedicated idle thread metadata and guarded kstack_alloc check. */
    {
        struct thread *idle = sched_idle_thread();
        TEST_ASSERT(idle != NULL, "dedicated idle thread exists");
        TEST_ASSERT_EQ(idle->id, (uint32_t)SCHED_IDLE_TID, "idle uses SCHED_IDLE_TID");
        TEST_ASSERT_EQ(idle->sched_prio, (uint8_t)SCHED_PRIO_IDLE, "idle prio is 39");
        TEST_ASSERT(idle->stack_base != NULL, "idle stack allocated via kstack_alloc");
        TEST_ASSERT_EQ(idle->stack_size, THREAD_STACK_SIZE, "idle stack is any thread's size: interrupts use it");
        TEST_ASSERT(vmm_guard_installed((uintptr_t)idle->stack_base - 1u), "with its guard below it");
        TEST_ASSERT(idle->rsp > (uint64_t)(uintptr_t)idle->stack_base + THREAD_STACK_SIZE - 4096u &&
                        idle->rsp < (uint64_t)(uintptr_t)idle->stack_base + THREAD_STACK_SIZE,
                    "and it starts from the top");
    }
}

struct sched_ev_wait_ctx {
    event_t *ev;
    volatile int finished;
};

struct sched_joiner_ctx {
    uint32_t target_tid;
    volatile int started;
    volatile int32_t collected_status;
    volatile int done;
};

static void sched_test_joiner_worker(void *arg)
{
    struct sched_joiner_ctx *ctx = (struct sched_joiner_ctx *)arg;
    __atomic_store_n(&ctx->started, 1, __ATOMIC_RELEASE);
    ctx->collected_status = thread_join(ctx->target_tid);
    __atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
}

static void sched_test_idle_worker(void *arg)
{
    struct sched_ev_wait_ctx *ctx = (struct sched_ev_wait_ctx *)arg;
    event_wait(ctx->ev);
    __atomic_store_n(&ctx->finished, 1, __ATOMIC_RELEASE);
}

static void test_sched_pi_and_lifecycle_invariants(void)
{
    struct task *cur = task_current();
    event_t wake_ev;
    struct sched_ev_wait_ctx wctx;
    int tid;
    struct thread *thr;
    uint32_t prev_cnt = 0;
    NTSTATUS st;
    int spin;

    event_init(&wake_ev, "sched_rq_test", EVENT_MANUAL_RESET, 0);
    wctx.ev = &wake_ev;
    wctx.finished = 0;

    TEST_ASSERT(sched_rq_dispatch_target() == sched_rq_for_cpu(0),
                "dispatch target is BSP CPU 0 run queue");
    TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                   "live dispatch rq invariants valid before lifecycle test");

    tid = kthread_create(sched_test_idle_worker, (void *)&wctx, 0);
    TEST_ASSERT(tid > 0, "kthread_create succeeds for lifecycle test");
    if (tid <= 0)
        return;

    thr = &cur->threads[tid];
    TEST_ASSERT_EQ(thr->sched_base_prio, (uint8_t)SCHED_PRIO_KERNEL,
                   "kthread defaults to kernel priority 5");

    /* Let the worker run until it genuinely blocks in event_wait(&wake_ev). */
    for (spin = 0; spin < 1000 && thr->event_blocked_on != &wake_ev; spin++)
        yield();
    TEST_ASSERT(thr->event_blocked_on == &wake_ev && thr->state == THREAD_BLOCKED,
                "worker registered on wake_ev and blocked");

    /* SSDT ThreadSchedPriority syscall dispatch: valid endpoints 0 and 39,
     * plus invalid 40 rejected with STATUS_INVALID_PARAMETER. */
    {
        uint32_t set_val = 0u, got_val = 99u, ret_len = 0u;
        st = ssdt_dispatch(SSDT_NtSetInformationThread, (uint64_t)(uint32_t)tid,
                           (uint64_t)ThreadSchedPriority, (uint64_t)(uintptr_t)&set_val,
                           sizeof(set_val), 0, 0);
        TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtSetInformationThread(ThreadSchedPriority=0) succeeds");
        st = ssdt_dispatch(SSDT_NtQueryInformationThread, (uint64_t)(uint32_t)tid,
                           (uint64_t)ThreadSchedPriority, (uint64_t)(uintptr_t)&got_val,
                           sizeof(got_val), (uint64_t)(uintptr_t)&ret_len, 0);
        TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtQueryInformationThread(ThreadSchedPriority) succeeds");
        TEST_ASSERT_EQ(got_val, 0u, "queried sched priority is 0");

        set_val = 39u;
        st = ssdt_dispatch(SSDT_NtSetInformationThread, (uint64_t)(uint32_t)tid,
                           (uint64_t)ThreadSchedPriority, (uint64_t)(uintptr_t)&set_val,
                           sizeof(set_val), 0, 0);
        TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtSetInformationThread(ThreadSchedPriority=39) succeeds");
        TEST_ASSERT_EQ(thr->sched_prio, 39u, "worker moved to sched prio 39");

        set_val = 40u;
        st = ssdt_dispatch(SSDT_NtSetInformationThread, (uint64_t)(uint32_t)tid,
                           (uint64_t)ThreadSchedPriority, (uint64_t)(uintptr_t)&set_val,
                           sizeof(set_val), 0, 0);
        TEST_ASSERT_EQ(st, STATUS_INVALID_PARAMETER,
                       "NtSetInformationThread(ThreadSchedPriority=40) rejected");
    }

    /* Per-source PI donations: removing an unrelated donation must preserve
     * any other active donation; equal-priority registration unboosts cleanly. */
    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)tid, 15u), 0,
                   "set worker to sched prio 15");
    TEST_ASSERT_EQ(thr->sched_prio, 15u, "worker effective sched_prio is 15");
    TEST_ASSERT_EQ(thread_boost_sched_priority(cur->pid, (uint32_t)tid, 15u), 1,
                   "equal-priority donation registers and returns 1");
    thread_unboost_sched_priority(cur->pid, (uint32_t)tid, 15u);

    TEST_ASSERT_EQ(thread_boost_sched_priority(cur->pid, (uint32_t)tid, 14u), 1,
                   "PI boosts 15 -> 14 despite identical NT compat value");
    TEST_ASSERT_EQ(thr->sched_prio, 14u, "worker boosted to 14");
    TEST_ASSERT_EQ(thread_boost_sched_priority(cur->pid, (uint32_t)tid, 10u), 1,
                   "second nested PI boosts 14 -> 10");
    TEST_ASSERT_EQ(thr->sched_prio, 10u, "worker boosted to 10");
    thread_unboost_sched_priority(cur->pid, (uint32_t)tid, 14u);
    TEST_ASSERT_EQ(thr->sched_prio, 10u,
                   "removing 14 donation preserves active 10 donation");
    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)tid, 25u), 0,
                   "lower base priority to 25 while PI donation at 10 is active");
    TEST_ASSERT_EQ(thr->sched_base_prio, 25u, "base updated to 25");
    TEST_ASSERT_EQ(thr->sched_prio, 10u, "active PI donation at 10 preserved across base change");
    thread_unboost_sched_priority(cur->pid, (uint32_t)tid, 10u);
    TEST_ASSERT_EQ(thr->sched_prio, 25u, "unboosting last donation reverts to base 25");
    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)tid, 5u), 0,
                   "restore worker to kernel priority 5");

    /* NtOpenThread for thread 0 must return a non-zero tagged handle distinct
     * from CURRENT_THREAD / 0 so siblings can target thread 0 unambiguously. */
    {
        HANDLE h0 = 0;
        CLIENT_ID cid = { .UniqueProcess = cur->pid, .UniqueThread = 0 };
        st = ssdt_dispatch(SSDT_NtOpenThread, (uint64_t)(uintptr_t)&h0, 0, 0,
                           (uint64_t)(uintptr_t)&cid, 0, 0);
        TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtOpenThread(tid=0) succeeds");
        TEST_ASSERT(h0 != 0 && h0 != (HANDLE)-2,
                    "NtOpenThread(tid=0) returns unambiguous non-zero handle");
    }

    /* Real event-waiter nested suspension:
     * 1) Resume-before-event: suspend blocked waiter (0->1), resume (1->0):
     *    must stay THREAD_BLOCKED and NOT enqueued while event is unsignalled. */
    st = ssdt_dispatch(SSDT_NtSuspendThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "suspend blocked event waiter");
    TEST_ASSERT_EQ(thr->suspended_while_blocked, 1u, "recorded suspended_while_blocked");
    st = ssdt_dispatch(SSDT_NtResumeThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "resume before event");
    TEST_ASSERT_EQ(thr->state, (uint32_t)THREAD_BLOCKED,
                   "resume-before-event keeps waiter BLOCKED");
    TEST_ASSERT_EQ(thr->rq_queued, 0u,
                   "resume-before-event does not enqueue waiter");

    /* 2) Event-before-resume with nested count 2: suspend twice, signal event,
     *    first resume keeps BLOCKED, final resume readies and enqueues! */
    st = ssdt_dispatch(SSDT_NtSuspendThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "nested suspend 1");
    st = ssdt_dispatch(SSDT_NtSuspendThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "nested suspend 2");

    event_set(&wake_ev);
    TEST_ASSERT_EQ(thr->state, (uint32_t)THREAD_BLOCKED,
                   "event_set leaves nested-suspended waiter BLOCKED");
    TEST_ASSERT_EQ(thr->rq_queued, 0u,
                   "event_set does not enqueue nested-suspended waiter");

    st = ssdt_dispatch(SSDT_NtResumeThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "nested resume 1 (count 2->1)");
    TEST_ASSERT_EQ(thr->state, (uint32_t)THREAD_BLOCKED,
                   "still BLOCKED at suspend_count 1");
    TEST_ASSERT_EQ(thr->rq_queued, 0u, "still off rq at suspend_count 1");

    st = ssdt_dispatch(SSDT_NtResumeThread, (uint64_t)(uint32_t)tid,
                       (uint64_t)(uintptr_t)&prev_cnt, 0, 0, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "nested resume 2 (count 1->0)");
    TEST_ASSERT_EQ(thr->state, (uint32_t)THREAD_READY, "final resume readies waiter");
    TEST_ASSERT_EQ(thr->rq_queued, 1u, "final resume enqueues waiter");
    TEST_ASSERT_EQ(thr->rq_prio, 5u, "waiter queued in bucket 5");
    TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                   "rq invariants valid after final resume");

    /* Let worker finish and verify it actually ran after final resume. */
    thread_join((uint32_t)tid);
    TEST_ASSERT_EQ(__atomic_load_n(&wctx.finished, __ATOMIC_ACQUIRE), 1,
                   "worker executed to completion after final resume");

    /* Dead/free slot priority mutation must fail closed. */
    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)tid, 10u), -1,
                   "sched_set_thread_priority rejects reaped/free slot");

    /* Remote NtTerminateThread must wake a sibling ALREADY blocked in
     * thread_join() and unlink the terminated target from the run queue. */
    {
        event_t term_ev;
        struct sched_ev_wait_ctx tctx;
        struct sched_joiner_ctx jctx;
        int target_tid, joiner_tid;

        event_init(&term_ev, "sched_term_ev", EVENT_MANUAL_RESET, 0);
        tctx.ev = &term_ev;
        tctx.finished = 0;
        target_tid = kthread_create(sched_test_idle_worker, (void *)&tctx, 0);
        TEST_ASSERT(target_tid > 0, "create target for remote NtTerminateThread");
        if (target_tid > 0) {
            for (spin = 0; spin < 1000 &&
                 cur->threads[target_tid].event_blocked_on != &term_ev; spin++)
                yield();

            jctx.target_tid = (uint32_t)target_tid;
            jctx.started = 0;
            jctx.collected_status = 0;
            jctx.done = 0;
            joiner_tid = kthread_create(sched_test_joiner_worker, (void *)&jctx, 0);
            TEST_ASSERT(joiner_tid > 0, "create joiner blocked on target");
            if (joiner_tid > 0) {
                for (spin = 0; spin < 1000 &&
                     (cur->threads[joiner_tid].state != THREAD_BLOCKED ||
                      cur->threads[joiner_tid].join_tid != target_tid); spin++)
                    yield();
                TEST_ASSERT_EQ(cur->threads[joiner_tid].state, (uint32_t)THREAD_BLOCKED,
                               "joiner is genuinely THREAD_BLOCKED before termination");
                TEST_ASSERT_EQ(cur->threads[joiner_tid].join_tid, target_tid,
                               "joiner join_tid points to target");

                st = ssdt_dispatch(SSDT_NtTerminateThread, (uint64_t)(uint32_t)target_tid,
                                   0x55, 0, 0, 0, 0);
                TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtTerminateThread succeeds");
                TEST_ASSERT_EQ(cur->threads[target_tid].state, (uint32_t)THREAD_DEAD,
                               "terminated thread marked THREAD_DEAD");
                TEST_ASSERT_EQ(cur->threads[target_tid].rq_queued, 0u,
                               "terminated thread unlinked from run queue");

                thread_join((uint32_t)joiner_tid);
                TEST_ASSERT_EQ(__atomic_load_n(&jctx.done, __ATOMIC_ACQUIRE), 1,
                               "blocked joiner woke and finished after remote terminate");
                TEST_ASSERT_EQ(jctx.collected_status, 0x55,
                               "blocked joiner collected remote exit status 0x55");
            }
        }
    }

    /* Terminating a QUEUED (THREAD_READY, rq_queued == 1) target must unlink
     * it from the run queue immediately and keep rq invariants valid. */
    {
        event_t q_ev;
        struct sched_ev_wait_ctx qctx;
        int qtid;

        event_init(&q_ev, "sched_qterm_ev", EVENT_MANUAL_RESET, 0);
        qctx.ev = &q_ev;
        qctx.finished = 0;
        qtid = kthread_create(sched_test_idle_worker, (void *)&qctx, 0);
        TEST_ASSERT(qtid > 0, "create queued target for NtTerminateThread");
        if (qtid > 0) {
            TEST_ASSERT_EQ(cur->threads[qtid].rq_queued, 1u,
                           "freshly created kthread is queued on run queue");
            st = ssdt_dispatch(SSDT_NtTerminateThread, (uint64_t)(uint32_t)qtid,
                               0x77, 0, 0, 0, 0);
            TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtTerminateThread on queued target succeeds");
            TEST_ASSERT_EQ(cur->threads[qtid].rq_queued, 0u,
                           "queued target unlinked from run queue immediately");
            TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                           "rq invariants valid after queued-target termination");
            TEST_ASSERT_EQ(thread_join((uint32_t)qtid), 0x77,
                           "thread_join collects queued-target exit status");
        }
    }

    TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                   "rq invariants valid after lifecycle test completion");
}

static volatile uint32_t s_cyc_pi_entered;

static void cyc_pi_wait_entry(void *arg)
{
    event_t *ev = (event_t *)arg;
    event_wait(ev);
    thread_exit(0);
}

static void cyc_pi_donor_entry(void *arg)
{
    mutex_t *m = (mutex_t *)arg;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    if (cur && thr)
        (void)sched_set_thread_priority(cur->pid, thr->id, 12u);
    __atomic_store_n(&s_cyc_pi_entered, 1u, __ATOMIC_RELEASE);
    mutex_lock(m);
    mutex_unlock(m);
    thread_exit(0);
}

static void test_sched_mutex_cyclic_pi_no_reentry(void)
{
    struct task *cur = task_current();
    event_t park_ev;
    mutex_t m, n;
    int ta, tb, td;
    uint64_t rflags;
    uint8_t ta_prio_after = 0, tb_prio_after = 0;
    uint32_t spins;

    event_init(&park_ev, "pi_cyc_park", EVENT_MANUAL_RESET, 0);
    mutex_init(&m, "pi_cyc_m");
    mutex_init(&n, "pi_cyc_n");
    __atomic_store_n(&s_cyc_pi_entered, 0u, __ATOMIC_RELEASE);

    ta = kthread_create(cyc_pi_wait_entry, (void *)&park_ev, 0);
    tb = kthread_create(cyc_pi_wait_entry, (void *)&park_ev, 0);
    TEST_ASSERT(ta > 0 && tb > 0, "created cyclic PI owner threads");
    if (ta <= 0 || tb <= 0) {
        event_set(&park_ev);
        if (ta > 0) (void)thread_join((uint32_t)ta);
        if (tb > 0) (void)thread_join((uint32_t)tb);
        return;
    }

    for (spins = 0; spins < 1000u &&
         (cur->threads[ta].event_blocked_on != &park_ev ||
          cur->threads[tb].event_blocked_on != &park_ev); spins++)
        yield();

    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)ta, 28u), 0, "set ta prio 28");
    TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)tb, 26u), 0, "set tb prio 26");

    /* Construct cycle: ta owns m and waits on n; tb owns n and waits on m. */
    rflags = local_irq_save();
    atomic_set(&m.locked, 1);
    m.owner_task = cur->pid;
    m.owner_thread = (uint32_t)ta;
    m.waiter_tasks[0] = cur->pid;
    m.waiter_threads[0] = (uint32_t)tb;
    m.num_waiters = 1;
    cur->threads[tb].mutex_blocked_on = &m;

    atomic_set(&n.locked, 1);
    n.owner_task = cur->pid;
    n.owner_thread = (uint32_t)tb;
    n.waiter_tasks[0] = cur->pid;
    n.waiter_threads[0] = (uint32_t)ta;
    n.num_waiters = 1;
    cur->threads[ta].mutex_blocked_on = &n;
    local_irq_restore(rflags);

    /* Direct recompute on a cyclic wait graph must terminate without hanging. */
    mutex_recompute_pi(&m);

    /* Stronger third donor acquires m via mutex_take_or_wait: must donate to
     * ta, release m->guard, propagate through n to tb, and stop at visited m. */
    td = kthread_create(cyc_pi_donor_entry, (void *)&m, 0);
    TEST_ASSERT(td > 0, "created stronger third donor thread");
    if (td > 0) {
        for (spins = 0; spins < 500u; spins++) {
            if (__atomic_load_n(&s_cyc_pi_entered, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&cur->threads[td].state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                break;
            yield();
        }
        ta_prio_after = cur->threads[ta].sched_prio;
        tb_prio_after = cur->threads[tb].sched_prio;
    }

    /* Tear down synthetic cycle and release m so donor finishes cleanly. */
    spin_lock_irqsave(&n.guard, &rflags);
    if (n.pi_active) {
        thread_unboost_sched_priority_local(cur->pid, (uint32_t)tb, n.pi_prio);
        n.pi_active = 0;
        n.pi_prio = 0;
    }
    n.num_waiters = 0;
    n.owner_task = 0;
    n.owner_thread = 0;
    atomic_set(&n.locked, 0);
    cur->threads[ta].mutex_blocked_on = (mutex_t *)0;
    spin_unlock_irqrestore(&n.guard, rflags);

    spin_lock_irqsave(&m.guard, &rflags);
    if (m.pi_active) {
        thread_unboost_sched_priority_local(cur->pid, (uint32_t)ta, m.pi_prio);
        m.pi_active = 0;
        m.pi_prio = 0;
    }
    m.num_waiters = 0;
    m.owner_task = 0;
    m.owner_thread = 0;
    atomic_set(&m.locked, 0);
    cur->threads[tb].mutex_blocked_on = (mutex_t *)0;
    if (td > 0) {
        cur->threads[td].mutex_blocked_on = (mutex_t *)0;
        task_wake_thread(cur, (uint32_t)td);
    }
    spin_unlock_irqrestore(&m.guard, rflags);

    if (td > 0)
        TEST_ASSERT_EQ(thread_join((uint32_t)td), 0, "donor thread joined cleanly");
    event_set(&park_ev);
    TEST_ASSERT_EQ(thread_join((uint32_t)ta), 0, "ta thread joined cleanly");
    TEST_ASSERT_EQ(thread_join((uint32_t)tb), 0, "tb thread joined cleanly");

    TEST_ASSERT_EQ(ta_prio_after, 12u, "donor boosted m owner ta to 12");
    TEST_ASSERT_EQ(tb_prio_after, 12u, "transitive propagation boosted n owner tb to 12");
}

struct timed_wait_ctx {
    HANDLE ev_handle;
    volatile uint32_t waiter_ready;
    volatile int32_t wait_status;
    volatile uint32_t signaler_ran;
};

static void timed_wait_signaler_entry(void *arg)
{
    struct timed_wait_ctx *ctx = (struct timed_wait_ctx *)arg;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    if (cur && thr)
        (void)sched_set_thread_priority(cur->pid, thr->id, 25u);
    while (!__atomic_load_n(&ctx->waiter_ready, __ATOMIC_ACQUIRE))
        yield();
    __atomic_store_n(&ctx->signaler_ran, 1u, __ATOMIC_RELEASE);
    (void)ssdt_dispatch(SSDT_NtSetEvent, (uint64_t)(uint32_t)ctx->ev_handle,
                        0, 0, 0, 0, 0);
    thread_exit(0);
}

static void timed_wait_waiter_entry(void *arg)
{
    struct timed_wait_ctx *ctx = (struct timed_wait_ctx *)arg;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    int64_t timeout_100ns = -5000000LL; /* 500 ms relative */
    NTSTATUS st;

    if (cur && thr)
        (void)sched_set_thread_priority(cur->pid, thr->id, 24u);
    __atomic_store_n(&ctx->waiter_ready, 1u, __ATOMIC_RELEASE);
    st = ssdt_dispatch(SSDT_NtWaitForSingleObject,
                       (uint64_t)(uint32_t)ctx->ev_handle,
                       0, (uint64_t)(uintptr_t)&timeout_100ns, 0, 0, 0);
    __atomic_store_n(&ctx->wait_status, (int32_t)st, __ATOMIC_RELEASE);
    thread_exit(0);
}

static void test_sched_timed_single_wait_does_not_starve_signaler(void)
{
    HANDLE ev_h = 0;
    NTSTATUS st;
    struct timed_wait_ctx ctx;
    int sig_tid, wait_tid;

    /* Create auto-reset, initially unsignaled NT event */
    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&ev_h,
                       0x1F0003ULL, 0, 1 /* SynchronizationEvent */, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "NtCreateEvent succeeded");
    if (!NT_SUCCESS(st))
        return;

    ctx.ev_handle = ev_h;
    ctx.waiter_ready = 0;
    ctx.wait_status = -1;
    ctx.signaler_ran = 0;

    sig_tid = kthread_create(timed_wait_signaler_entry, &ctx, 0);
    wait_tid = kthread_create(timed_wait_waiter_entry, &ctx, 0);
    TEST_ASSERT(sig_tid > 0 && wait_tid > 0, "created waiter and signaler threads");
    if (sig_tid <= 0 || wait_tid <= 0) {
        __atomic_store_n(&ctx.waiter_ready, 1u, __ATOMIC_RELEASE);
        (void)ssdt_dispatch(SSDT_NtSetEvent, (uint64_t)(uint32_t)ev_h,
                            0, 0, 0, 0, 0);
        if (wait_tid > 0)
            (void)thread_join((uint32_t)wait_tid);
        if (sig_tid > 0)
            (void)thread_join((uint32_t)sig_tid);
        (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)ev_h, 0, 0, 0, 0, 0);
        return;
    }
    TEST_ASSERT_EQ(thread_join((uint32_t)wait_tid), 0, "waiter joined");
    TEST_ASSERT_EQ(thread_join((uint32_t)sig_tid), 0, "signaler joined");

    TEST_ASSERT_EQ(__atomic_load_n(&ctx.signaler_ran, __ATOMIC_ACQUIRE), 1u,
                   "level-25 sole signaler ran while level-24 waiter blocked");
    TEST_ASSERT_EQ((NTSTATUS)__atomic_load_n(&ctx.wait_status, __ATOMIC_ACQUIRE),
                   STATUS_SUCCESS,
                   "level-24 timed NtWaitForSingleObject succeeded instead of starving");

    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)ev_h, 0, 0, 0, 0, 0);
}

static event_t s_proc_retire_ev;
static volatile uint32_t s_proc_retire_ready;
static volatile uint32_t s_norm_sib_created;
static volatile uint32_t s_rem_sib_created;
static volatile uint32_t s_norm_sib_queued;
static volatile uint32_t s_rem_sib_queued;
static event_t s_ap_wake_ev;
static volatile uint32_t s_ap_wake_ran;
static volatile uint32_t s_ap_wake_dpc_cpu;
static volatile uint32_t s_ap_wake_exec_cpu;

static void proc_retire_sibling_entry(void *arg)
{
    (void)arg;
    for (;;)
        yield();
}

static void proc_retire_normal_entry(void)
{
    struct task *cur = task_current();
    int sib = kthread_create(proc_retire_sibling_entry, (void *)0, 0);
    if (sib > 0 && cur &&
        sched_set_thread_priority(cur->pid, (uint32_t)sib, 30u) == 0) {
        run_queue_t *rq = sched_rq_dispatch_target();
        uint64_t flags;
        uint32_t queued;
        spin_lock_irqsave(&rq->lock, &flags);
        queued = (cur->threads[sib].rq_queued == 1u &&
                  cur->threads[sib].rq_owner == rq) ? 1u : 0u;
        spin_unlock_irqrestore(&rq->lock, flags);
        __atomic_store_n(&s_norm_sib_queued, queued, __ATOMIC_RELEASE);
        __atomic_store_n(&s_norm_sib_created, 1u, __ATOMIC_RELEASE);
    }
    task_exit(0x42);
}

static void proc_retire_remote_entry(void)
{
    struct task *cur = task_current();
    int sib = kthread_create(proc_retire_sibling_entry, (void *)0, 0);
    if (sib > 0 && cur &&
        sched_set_thread_priority(cur->pid, (uint32_t)sib, 30u) == 0) {
        run_queue_t *rq = sched_rq_dispatch_target();
        uint64_t flags;
        uint32_t queued;
        spin_lock_irqsave(&rq->lock, &flags);
        queued = (cur->threads[sib].rq_queued == 1u &&
                  cur->threads[sib].rq_owner == rq) ? 1u : 0u;
        spin_unlock_irqrestore(&rq->lock, flags);
        __atomic_store_n(&s_rem_sib_queued, queued, __ATOMIC_RELEASE);
        __atomic_store_n(&s_rem_sib_created, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_proc_retire_ready, 1u, __ATOMIC_RELEASE);
    event_wait(&s_proc_retire_ev);
    task_exit(0);
}

static void ap_wake_worker_entry(void *arg)
{
    (void)arg;
    event_wait(&s_ap_wake_ev);
    __atomic_store_n(&s_ap_wake_exec_cpu, smp_this_cpu()->cpu_id, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ap_wake_ran, 1u, __ATOMIC_RELEASE);
    thread_exit(0);
}

static void ap_wake_dpc_cb(struct _KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    __atomic_store_n(&s_ap_wake_dpc_cpu, smp_this_cpu()->cpu_id, __ATOMIC_RELEASE);
    event_set(&s_ap_wake_ev);
}

static void test_sched_process_retirement_and_ap_wakeup(void)
{
    int pid_norm, pid_rem;
    struct task *t_norm, *t_rem;
    uint32_t i, spins;

    /* 1. Normal process exit with a queued sibling thread */
    __atomic_store_n(&s_norm_sib_created, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_norm_sib_queued, 0u, __ATOMIC_RELEASE);
    pid_norm = task_create(proc_retire_normal_entry, "rq_ret_norm");
    TEST_ASSERT(pid_norm > 0, "created normal-exit child process");
    if (pid_norm > 0) {
        int rc;
        t_norm = task_get_by_pid((uint32_t)pid_norm);
        TEST_ASSERT(t_norm != (struct task *)0, "normal-exit child task found");
        if (t_norm) {
            for (spins = 0; spins < 500u &&
                 __atomic_load_n(&t_norm->state, __ATOMIC_ACQUIRE) != TASK_DEAD; spins++)
                yield();
            TEST_ASSERT_EQ(__atomic_load_n(&s_norm_sib_created, __ATOMIC_ACQUIRE), 1u,
                           "normal-exit child created queued sibling");
            TEST_ASSERT_EQ(__atomic_load_n(&s_norm_sib_queued, __ATOMIC_ACQUIRE), 1u,
                           "normal-exit sibling verified queued on BSP rq before exit");
            TEST_ASSERT_EQ(__atomic_load_n(&t_norm->state, __ATOMIC_ACQUIRE),
                           (uint32_t)TASK_DEAD,
                           "normal-exit child reached TASK_DEAD before reap");
            for (i = 0; i < t_norm->num_threads; i++)
                TEST_ASSERT_EQ(t_norm->threads[i].rq_queued, 0u,
                               "normal-exit child thread unlinked before reap");
        }
        rc = task_waitpid((uint32_t)pid_norm);
        TEST_ASSERT_EQ(rc, 0x42, "normal-exit child returned status 0x42");
        TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                       "rq invariants valid after normal process exit + reap");
        task_test_reclaim_tail_slot((uint32_t)pid_norm);
    }

    /* 2. Remote process termination with a queued sibling thread */
    event_init(&s_proc_retire_ev, "proc_ret_ev", EVENT_MANUAL_RESET, 0);
    __atomic_store_n(&s_proc_retire_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rem_sib_created, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rem_sib_queued, 0u, __ATOMIC_RELEASE);
    pid_rem = task_create(proc_retire_remote_entry, "rq_ret_rem");
    TEST_ASSERT(pid_rem > 0, "created remote-terminate child process");
    if (pid_rem > 0) {
        int rc;
        for (spins = 0; spins < 500u &&
             !__atomic_load_n(&s_proc_retire_ready, __ATOMIC_ACQUIRE); spins++)
            yield();
        TEST_ASSERT_EQ(__atomic_load_n(&s_proc_retire_ready, __ATOMIC_ACQUIRE), 1u,
                       "remote child reached ready state");
        TEST_ASSERT_EQ(__atomic_load_n(&s_rem_sib_created, __ATOMIC_ACQUIRE), 1u,
                       "remote child created queued sibling");
        TEST_ASSERT_EQ(__atomic_load_n(&s_rem_sib_queued, __ATOMIC_ACQUIRE), 1u,
                       "remote sibling verified queued on BSP rq before kill");
        t_rem = task_get_by_pid((uint32_t)pid_rem);
        TEST_ASSERT(t_rem != (struct task *)0, "remote child task found");
        if (t_rem) {
            task_terminate_remote(t_rem, 0x55);
            for (i = 0; i < t_rem->num_threads; i++)
                TEST_ASSERT_EQ(t_rem->threads[i].rq_queued, 0u,
                               "remotely terminated child thread unlinked from rq");
        }
        rc = task_waitpid((uint32_t)pid_rem);
        TEST_ASSERT_EQ(rc, 0x55, "remotely terminated child returned status 0x55");
        TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                       "rq invariants valid after remote process termination + reap");
        task_test_reclaim_tail_slot((uint32_t)pid_rem);
    }

    /* 3. AP-originated wakeup places waiter on BSP queue and executes it */
    {
        uint32_t me = smp_this_cpu()->cpu_id, ap_slot;
        for (ap_slot = 1; ap_slot < MAX_CPUS; ap_slot++) {
            if (ap_slot != me && smp_cpu_is_online(ap_slot))
                break;
        }
        if (ap_slot < MAX_CPUS) {
            struct task *cur = task_current();
            KDPC dpc;
            int wtid;

            event_init(&s_ap_wake_ev, "ap_wake_ev", EVENT_MANUAL_RESET, 0);
            __atomic_store_n(&s_ap_wake_ran, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_ap_wake_dpc_cpu, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_ap_wake_exec_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);

            wtid = kthread_create(ap_wake_worker_entry, (void *)0, 0);
            TEST_ASSERT(wtid > 0, "created AP-wakeup worker thread");
            if (wtid > 0) {
                for (spins = 0; spins < 500u &&
                     cur->threads[wtid].event_blocked_on != &s_ap_wake_ev; spins++)
                    yield();
                TEST_ASSERT(cur->threads[wtid].event_blocked_on == &s_ap_wake_ev,
                            "AP-wakeup worker blocked on event before AP DPC");

                KeInitializeDpc(&dpc, ap_wake_dpc_cb, (void *)0);
                KeSetTargetProcessorDpc(&dpc, (uint8_t)ap_slot);
                KeInsertQueueDpc(&dpc, (void *)0, (void *)0);
                KeFlushQueuedDpcs();

                TEST_ASSERT_EQ(thread_join((uint32_t)wtid), 0,
                               "AP-woken worker executed and joined");
                TEST_ASSERT_EQ(__atomic_load_n(&s_ap_wake_dpc_cpu, __ATOMIC_ACQUIRE),
                               ap_slot, "wakeup originated on AP");
                TEST_ASSERT_EQ(__atomic_load_n(&s_ap_wake_ran, __ATOMIC_ACQUIRE),
                               1u, "AP-woken worker ran on BSP");
                TEST_ASSERT_EQ(__atomic_load_n(&s_ap_wake_exec_cpu, __ATOMIC_ACQUIRE),
                               0u, "AP-woken worker executed on BSP CPU 0");
                TEST_ASSERT_EQ(rq_verify_invariants(sched_rq_dispatch_target()), 0,
                               "rq invariants valid after AP-originated wakeup");
            }
        }
    }
}

/* ---- Regression: 8-mutex transitive PI chain boundary ---- */
static volatile uint32_t s_pi8_donor_entered = 0;
static volatile uint32_t s_pi8_order_seq = 0;
static volatile uint32_t s_pi8_owner7_order = 0;
static volatile uint32_t s_pi8_comp_order = 0;

static void pi8_owner7_entry(void *arg)
{
    event_t *go_ev = (event_t *)arg;
    event_wait(go_ev);
    __atomic_store_n(&s_pi8_owner7_order,
                     __atomic_add_fetch(&s_pi8_order_seq, 1u, __ATOMIC_ACQ_REL),
                     __ATOMIC_RELEASE);
    thread_exit(0);
}

static void pi8_comp_entry(void *arg)
{
    event_t *go_ev = (event_t *)arg;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    if (cur && thr)
        (void)sched_set_thread_priority(cur->pid, thr->id, 20u);
    event_wait(go_ev);
    __atomic_store_n(&s_pi8_comp_order,
                     __atomic_add_fetch(&s_pi8_order_seq, 1u, __ATOMIC_ACQ_REL),
                     __ATOMIC_RELEASE);
    thread_exit(0);
}

static void pi8_donor_entry(void *arg)
{
    mutex_t *m = (mutex_t *)arg;
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    if (cur && thr)
        (void)sched_set_thread_priority(cur->pid, thr->id, 12u);
    __atomic_store_n(&s_pi8_donor_entered, 1u, __ATOMIC_RELEASE);
    mutex_lock(m);
    mutex_unlock(m);
    thread_exit(0);
}

static void test_sched_eight_mutex_pi_chain_boundary(void)
{
    struct task *cur = task_current();
    event_t park_ev, go_ev;
    mutex_t m[8];
    int owners[8];
    int td, tcomp;
    uint32_t i, spins;
    uint64_t rflags;
    uint8_t final_prio = 39u;

    event_init(&park_ev, "pi8_park", EVENT_MANUAL_RESET, 0);
    event_init(&go_ev, "pi8_go", EVENT_MANUAL_RESET, 0);
    __atomic_store_n(&s_pi8_donor_entered, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_pi8_order_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_pi8_owner7_order, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_pi8_comp_order, 0u, __ATOMIC_RELEASE);

    for (i = 0; i < 8u; i++) {
        mutex_init(&m[i], "pi8_m");
        owners[i] = kthread_create(i == 7u ? pi8_owner7_entry : cyc_pi_wait_entry,
                                   (void *)(i == 7u ? &go_ev : &park_ev), 0);
        TEST_ASSERT(owners[i] > 0, "created 8-mutex PI owner thread");
        if (owners[i] <= 0) {
            uint32_t k;
            event_set(&park_ev);
            event_set(&go_ev);
            for (k = 0; k < i; k++)
                (void)thread_join((uint32_t)owners[k]);
            return;
        }
    }

    tcomp = kthread_create(pi8_comp_entry, (void *)&go_ev, 0);
    TEST_ASSERT(tcomp > 0, "created prio-20 competitor thread");

    for (spins = 0; spins < 1000u; spins++) {
        int all_parked = 1;
        for (i = 0; i < 7u; i++) {
            if (cur->threads[owners[i]].event_blocked_on != &park_ev) {
                all_parked = 0;
                break;
            }
        }
        if (cur->threads[owners[7]].event_blocked_on != &go_ev)
            all_parked = 0;
        if (tcomp > 0 && cur->threads[tcomp].event_blocked_on != &go_ev)
            all_parked = 0;
        if (all_parked)
            break;
        yield();
    }

    for (i = 0; i < 8u; i++)
        TEST_ASSERT_EQ(sched_set_thread_priority(cur->pid, (uint32_t)owners[i], 30u), 0,
                       "set owner prio 30");

    /* Chain: owners[i] owns m[i]; owners[i] waits on m[i+1] for i=0..6.
     * Donor blocks on m[0] (hop 0 -> owners[0]) and must propagate through
     * m[1..7] all the way to owners[7] (the 8th owner in the chain). */
    rflags = local_irq_save();
    for (i = 0; i < 8u; i++) {
        atomic_set(&m[i].locked, 1);
        m[i].owner_task = cur->pid;
        m[i].owner_thread = (uint32_t)owners[i];
        if (i > 0u) {
            m[i].waiter_tasks[0] = cur->pid;
            m[i].waiter_threads[0] = (uint32_t)owners[i - 1u];
            m[i].num_waiters = 1u;
            cur->threads[owners[i - 1u]].mutex_blocked_on = &m[i];
        }
    }
    local_irq_restore(rflags);

    td = kthread_create(pi8_donor_entry, (void *)&m[0], 0);
    TEST_ASSERT(td > 0, "created 8-mutex PI donor thread");
    if (td > 0) {
        for (spins = 0; spins < 500u; spins++) {
            if (__atomic_load_n(&s_pi8_donor_entered, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&cur->threads[td].state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED)
                break;
            yield();
        }
        final_prio = cur->threads[owners[7]].sched_prio;
    }

    /* Release BOTH boosted owners[7] (prio 12) and prio-20 competitor onto
     * the run queue simultaneously and assert actual dispatch order. */
    event_set(&go_ev);
    TEST_ASSERT_EQ(thread_join((uint32_t)owners[7]), 0, "8th owner ran and joined");
    if (tcomp > 0)
        TEST_ASSERT_EQ(thread_join((uint32_t)tcomp), 0, "prio-20 competitor joined");

    TEST_ASSERT_EQ(final_prio, 12u, "8-mutex PI chain reaches 8th owner");
    TEST_ASSERT_EQ(__atomic_load_n(&s_pi8_owner7_order, __ATOMIC_ACQUIRE), 1u,
                   "boosted 8th owner dispatched before prio-20 competitor");
    if (tcomp > 0) {
        TEST_ASSERT_EQ(__atomic_load_n(&s_pi8_comp_order, __ATOMIC_ACQUIRE), 2u,
                       "prio-20 competitor ran second");
    }

    /* Cleanly tear down synthetic 8-mutex chain and release m[0] for donor. */
    for (i = 8u; i > 0u; i--) {
        uint32_t idx = i - 1u;
        spin_lock_irqsave(&m[idx].guard, &rflags);
        if (m[idx].pi_active) {
            thread_unboost_sched_priority_local(cur->pid, (uint32_t)owners[idx], m[idx].pi_prio);
            m[idx].pi_active = 0;
            m[idx].pi_prio = 0;
        }
        m[idx].num_waiters = 0;
        m[idx].owner_task = 0;
        m[idx].owner_thread = 0;
        atomic_set(&m[idx].locked, 0);
        if (idx > 0u)
            cur->threads[owners[idx - 1u]].mutex_blocked_on = (mutex_t *)0;
        if (idx == 0u && td > 0) {
            cur->threads[td].mutex_blocked_on = (mutex_t *)0;
            task_wake_thread(cur, (uint32_t)td);
        }
        spin_unlock_irqrestore(&m[idx].guard, rflags);
    }

    if (td > 0)
        TEST_ASSERT_EQ(thread_join((uint32_t)td), 0, "8-mutex PI donor joined");
    event_set(&park_ev);
    for (i = 0; i < 7u; i++)
        TEST_ASSERT_EQ(thread_join((uint32_t)owners[i]), 0, "8-mutex PI owner joined");
}

/* ---- Regression: timed event pre-deadline vs post-deadline outcome ---- */
static void test_sched_timed_event_outcome_serialization(void)
{
    event_t ev;
    struct thread *thr = thread_current();

    event_init(&ev, "timed_ser", EVENT_AUTO_RESET, 0);

    /* Case 1: pre-deadline signal must win even if timeout DPC fires later. */
    thr->wait_deadline_ns = uptime_ns() + 500000000ULL;
    thr->wait_gen = 42u;
    thr->wait_dpc_gen = 42u;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_PENDING, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    {
        uint8_t exp = THREAD_WAIT_PENDING;
        int won = __atomic_compare_exchange_n(&thr->wait_outcome, &exp,
                                              THREAD_WAIT_SIGNALED, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        TEST_ASSERT_EQ(won, 1, "pre-deadline signal wins CAS");
    }
    /* Simulate timeout DPC firing during delayed dispatch: must NOT overwrite SIGNALED. */
    sched_wait_timeout_dpc((KDPC *)0, thr, (void *)0, (void *)0);
    TEST_ASSERT_EQ(__atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE),
                   THREAD_WAIT_SIGNALED, "delayed DPC preserves pre-deadline SIGNALED");

    /* Case 1b: stale-generation DPC must NOT time out a new pending wait. */
    thr->wait_gen = 43u;
    thr->wait_dpc_gen = 42u;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_PENDING, __ATOMIC_RELEASE);
    sched_wait_timeout_dpc((KDPC *)0, thr, (void *)0, (void *)0);
    TEST_ASSERT_EQ(__atomic_load_n(&thr->wait_outcome, __ATOMIC_ACQUIRE),
                   THREAD_WAIT_PENDING, "stale-generation DPC ignored");

    /* Case 2: event_wait_timeout on unsignalled event returns 0 on expiry. */
    thr->wait_deadline_ns = 0ULL;
    __atomic_store_n(&thr->wait_outcome, THREAD_WAIT_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thr->wait_timed_out, 0u, __ATOMIC_RELEASE);
    TEST_ASSERT_EQ(event_wait_timeout(&ev, 5u), 0, "unsignalled timed event expires");
    TEST_ASSERT_EQ(atomic_read(&ev.state), 0, "expired event remains unsignalled");

    /* Case 3: signalled event succeeds immediately via event_wait_timeout. */
    event_set(&ev);
    TEST_ASSERT_EQ(event_wait_timeout(&ev, 50u), 1, "signalled timed event succeeds");
}

/* ---- Regression: finite mutex & semaphore sub-tick waits ---- */
struct subtick_wait_ctx {
    mutex_t *m;
    semaphore_t *s;
    volatile uint32_t started;
    volatile int result;
};

static void subtick_mutex_waiter(void *arg)
{
    struct subtick_wait_ctx *ctx = (struct subtick_wait_ctx *)arg;
    __atomic_store_n(&ctx->started, 1u, __ATOMIC_RELEASE);
    ctx->result = mutex_lock_timeout(ctx->m, 500u);
    if (ctx->result == 1)
        mutex_unlock(ctx->m);
    thread_exit(0);
}

static void subtick_sem_waiter(void *arg)
{
    struct subtick_wait_ctx *ctx = (struct subtick_wait_ctx *)arg;
    __atomic_store_n(&ctx->started, 1u, __ATOMIC_RELEASE);
    ctx->result = sem_wait_timeout(ctx->s, 500u);
    thread_exit(0);
}

static void test_sched_finite_mutex_sem_subtick_wait(void)
{
    mutex_t m;
    semaphore_t s;
    struct subtick_wait_ctx mctx, sctx;
    int mtid, stid;
    uint32_t spins;

    mutex_init(&m, "subtick_m");
    sem_init(&s, "subtick_s", 0);

    /* Finite mutex: lock held by us, waiter registers on m, we unlock -> waiter wins. */
    mutex_lock(&m);
    mctx.m = &m;
    mctx.s = (semaphore_t *)0;
    mctx.started = 0u;
    mctx.result = -1;
    mtid = kthread_create(subtick_mutex_waiter, &mctx, 0);
    TEST_ASSERT(mtid > 0, "created finite mutex waiter");
    if (mtid > 0) {
        for (spins = 0; spins < 500u &&
             (!__atomic_load_n(&mctx.started, __ATOMIC_ACQUIRE) || m.num_waiters == 0u);
             spins++)
            yield();
        mutex_unlock(&m);
        TEST_ASSERT_EQ(thread_join((uint32_t)mtid), 0, "finite mutex waiter joined");
        TEST_ASSERT_EQ(mctx.result, 1, "finite mutex waiter acquired on unlock");
    } else {
        mutex_unlock(&m);
    }

    /* Finite mutex timeout: held by us, waiter expires cleanly. */
    mutex_lock(&m);
    TEST_ASSERT_EQ(mutex_lock_timeout(&m, 0u), 0, "0ms mutex timeout fails immediately");
    mutex_unlock(&m);

    /* Finite semaphore: waiter registers on s, we signal -> waiter wins. */
    sctx.m = (mutex_t *)0;
    sctx.s = &s;
    sctx.started = 0u;
    sctx.result = -1;
    stid = kthread_create(subtick_sem_waiter, &sctx, 0);
    TEST_ASSERT(stid > 0, "created finite sem waiter");
    if (stid > 0) {
        for (spins = 0; spins < 500u &&
             (!__atomic_load_n(&sctx.started, __ATOMIC_ACQUIRE) || s.num_waiters == 0u);
             spins++)
            yield();
        sem_signal(&s);
        TEST_ASSERT_EQ(thread_join((uint32_t)stid), 0, "finite sem waiter joined");
        TEST_ASSERT_EQ(sctx.result, 1, "finite sem waiter acquired on signal");
    }
    TEST_ASSERT_EQ(sem_wait_timeout(&s, 5u), 0, "empty sem expires cleanly");
}

/* ---- Regression: multi-object WaitAny/WaitAll subscriber wake ---- */
struct multi_wait_ctx {
    HANDLE handles[2];
    uint32_t wait_type;
    volatile uint32_t waiter_started;
    volatile int32_t status;
};

static void multi_wait_entry(void *arg)
{
    struct multi_wait_ctx *ctx = (struct multi_wait_ctx *)arg;
    int64_t timeout_100ns = -5000000LL; /* 500 ms */
    NTSTATUS st;
    __atomic_store_n(&ctx->waiter_started, 1u, __ATOMIC_RELEASE);
    st = ssdt_dispatch(SSDT_NtWaitForMultipleObjects, 2,
                       (uint64_t)(uintptr_t)ctx->handles,
                       ctx->wait_type, 0, (uint64_t)(uintptr_t)&timeout_100ns, 0);
    __atomic_store_n(&ctx->status, (int32_t)st, __ATOMIC_RELEASE);
    thread_exit(0);
}

static void test_sched_multi_wait_subscriber_and_deadline(void)
{
    HANDLE h0 = 0, h1 = 0;
    NTSTATUS st;
    struct multi_wait_ctx ctx;
    int wtid;
    uint32_t spins;

    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&h0,
                       0x1F0003, 0, 1 /* SynchronizationEvent */, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "create multi-wait event 0");
    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&h1,
                       0x1F0003, 0, 1 /* SynchronizationEvent */, 0, 0);
    TEST_ASSERT_EQ(st, STATUS_SUCCESS, "create multi-wait event 1");
    if (!h0 || !h1) {
        if (h0) (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h0, 0, 0, 0, 0, 0);
        if (h1) (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h1, 0, 0, 0, 0, 0);
        return;
    }

    /* WaitAny: signal h1 while waiter is subscribed and blocked -> STATUS_WAIT_0 + 1. */
    ctx.handles[0] = h0;
    ctx.handles[1] = h1;
    ctx.wait_type = 1; /* WaitAny */
    ctx.waiter_started = 0u;
    ctx.status = -1;
    wtid = kthread_create(multi_wait_entry, &ctx, 0);
    TEST_ASSERT(wtid > 0, "created WaitAny subscriber thread");
    if (wtid > 0) {
        for (spins = 0; spins < 500u && !__atomic_load_n(&ctx.waiter_started, __ATOMIC_ACQUIRE); spins++)
            yield();
        yield();
        (void)ssdt_dispatch(SSDT_NtSetEvent, (uint64_t)(uint32_t)h1, 0, 0, 0, 0, 0);
        TEST_ASSERT_EQ(thread_join((uint32_t)wtid), 0, "WaitAny subscriber joined");
        TEST_ASSERT_EQ((uint32_t)ctx.status, (uint32_t)(STATUS_WAIT_0 + 1u),
                       "WaitAny woke immediately on h1");
    }

    /* WaitAll: signal h0 then h1 -> STATUS_SUCCESS. */
    ctx.wait_type = 0; /* WaitAll */
    ctx.waiter_started = 0u;
    ctx.status = -1;
    wtid = kthread_create(multi_wait_entry, &ctx, 0);
    TEST_ASSERT(wtid > 0, "created WaitAll subscriber thread");
    if (wtid > 0) {
        for (spins = 0; spins < 500u && !__atomic_load_n(&ctx.waiter_started, __ATOMIC_ACQUIRE); spins++)
            yield();
        yield();
        (void)ssdt_dispatch(SSDT_NtSetEvent, (uint64_t)(uint32_t)h0, 0, 0, 0, 0, 0);
        yield();
        (void)ssdt_dispatch(SSDT_NtSetEvent, (uint64_t)(uint32_t)h1, 0, 0, 0, 0, 0);
        TEST_ASSERT_EQ(thread_join((uint32_t)wtid), 0, "WaitAll subscriber joined");
        TEST_ASSERT_EQ((uint32_t)ctx.status, (uint32_t)STATUS_SUCCESS,
                       "WaitAll woke when both events signalled");
    }

    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h0, 0, 0, 0, 0, 0);
    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h1, 0, 0, 0, 0, 0);
}

/* Regression: per-subscriber semaphore deadline accounting (>32 permits,
 * mixed deadlines, partial drain + refill) and atomic WaitAll (no provisional
 * consumption or semaphore max overflow when a later object is not ready). */
static void test_sched_sem_fifo_overflow_and_waitall_restore(void)
{
    semaphore_t s;
    struct thread t_early, t_late;
    struct sched_wait_sub sub_early, sub_late;
    uint64_t d1, d2;
    uint32_t i;
    HANDLE h_ev = INVALID_HANDLE_VALUE, h_sem = INVALID_HANDLE_VALUE;
    HANDLE hs[2];
    int64_t zero_to = 0;
    NTSTATUS st;

    sem_init(&s, "per_sub_sem", 0);
    memset(&t_early, 0, sizeof(t_early));
    memset(&t_late, 0, sizeof(t_late));
    memset(&sub_early, 0, sizeof(sub_early));
    memset(&sub_late, 0, sizeof(sub_late));
    t_early.parent_task = task_current()->pid;
    t_late.parent_task  = task_current()->pid;
    sub_early.thr = &t_early;
    sub_late.thr  = &t_late;

    /* Each deadline is placed only after the permits that must precede it
     * have been posted: a signal credits a sub from its thread's deadline at
     * that moment, so a test preempted while posting can no longer push a
     * permit past a deadline fixed in advance (a 2 ms window did, under load). */
    t_early.wait_deadline_ns = ~0ULL;
    t_late.wait_deadline_ns  = ~0ULL;
    sem_sub_attach(&s, &sub_early);
    sem_sub_attach(&s, &sub_late);

    /* Post 40 permits before d1 (beyond old 16/32 limits) */
    for (i = 0; i < 40u; i++)
        sem_signal(&s);
    d1 = uptime_ns() + 1ULL;
    __atomic_store_n(&t_early.wait_deadline_ns, d1, __ATOMIC_RELEASE);
    {
        uint32_t spins = 0;
        while (uptime_ns() <= d1 && ++spins < 16000000u)
            __asm__ volatile("pause");
        TEST_ASSERT(uptime_ns() > d1, "monotonic clock advanced past d1");
    }
    /* Post 1 permit in (d1, d2) */
    sem_signal(&s);
    d2 = uptime_ns() + 1ULL;
    __atomic_store_n(&t_late.wait_deadline_ns, d2, __ATOMIC_RELEASE);
    {
        uint32_t spins = 0;
        while (uptime_ns() <= d2 && ++spins < 16000000u)
            __asm__ volatile("pause");
        TEST_ASSERT(uptime_ns() > d2, "monotonic clock advanced past d2");
    }
    /* Post 1 permit after d2 */
    sem_signal(&s);

    /* Drain 39 permits, then refill 1 post-d2 permit (partial drain + refill) */
    for (i = 0; i < 39u; i++)
        TEST_ASSERT_EQ(sem_trywait(&s), 1, "drained one of first 39 permits");
    sem_signal(&s);

    /* 40th pre-d1 permit is still eligible for sub_early */
    TEST_ASSERT_EQ(sem_trywait_before_sub(&s, &sub_early, d1), 1,
                   "40th pre-d1 permit accepted for sub_early");
    /* Next permit arrived in (d1, d2): rejected by sub_early, accepted by sub_late */
    TEST_ASSERT_EQ(sem_trywait_before_sub(&s, &sub_early, d1), 0,
                   "post-d1 permit rejected for sub_early");
    TEST_ASSERT_EQ(sem_trywait_before_sub(&s, &sub_late, d2), 1,
                   "pre-d2 permit accepted for sub_late");
    /* Remaining 2 permits arrived after d2: rejected by both */
    TEST_ASSERT_EQ(sem_trywait_before_sub(&s, &sub_late, d2), 0,
                   "post-d2 permit rejected for sub_late");

    sem_sub_detach(&s, &sub_early);
    sem_sub_detach(&s, &sub_late);

    /* Verify atomic sem_signal_checked enforces MaximumCount and captures exact PreviousCount */
    {
        semaphore_t cs;
        int32_t prev = -1;
        sem_init(&cs, "checked_sem", 0);
        TEST_ASSERT_EQ(sem_signal_checked(&cs, 1, 1, &prev), 1,
                       "sem_signal_checked succeeds 0 -> 1 (max=1)");
        TEST_ASSERT_EQ(prev, 0, "sem_signal_checked captured PreviousCount=0");
        TEST_ASSERT_EQ(sem_signal_checked(&cs, 1, 1, &prev), 0,
                       "sem_signal_checked rejects 1 -> 2 when max=1");
        TEST_ASSERT_EQ(sem_value(&cs), 1, "semaphore count stayed at MaximumCount=1");
    }

    /* Verify pre-existing permit captured when attached before deadline is set,
     * and post-deadline permit is rejected once deadline passes. */
    {
        semaphore_t pre_s;
        struct thread pre_thr;
        struct sched_wait_sub pre_sub;
        uint64_t past_dl;
        memset(&pre_thr, 0, sizeof(pre_thr));
        memset(&pre_sub, 0, sizeof(pre_sub));
        sem_init(&pre_s, "pre_ready_sem", 1);
        pre_thr.wait_deadline_ns = 0ULL; /* attach before deadline published */
        pre_sub.thr = &pre_thr;
        sem_sub_attach(&pre_s, &pre_sub);
        TEST_ASSERT_EQ(pre_sub.sem_eligible, 1u,
                       "pre-existing semaphore permit captured at attach before deadline");
        past_dl = uptime_ns() - 1ULL;
        __atomic_store_n(&pre_thr.wait_deadline_ns, past_dl, __ATOMIC_RELEASE);
        sem_signal(&pre_s); /* post-deadline release must not add eligibility */
        TEST_ASSERT_EQ(pre_sub.sem_eligible, 1u,
                       "post-deadline semaphore release did not inflate sem_eligible");
        TEST_ASSERT_EQ(sem_trywait_before_sub(&pre_s, &pre_sub, past_dl), 1,
                       "pre-existing permit still consumable after deadline");
        TEST_ASSERT_EQ(sem_trywait_before_sub(&pre_s, &pre_sub, past_dl), 0,
                       "post-deadline permit rejected");
        sem_sub_detach(&pre_s, &pre_sub);
    }

    /* Real NtWaitForMultipleObjects(WaitAll) with ready auto-reset event +
     * unready semaphore: must return STATUS_TIMEOUT and leave the auto-reset
     * event STILL signalled (zero provisional consumption). */
    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&h_ev,
                       0, 0, 1 /* auto-reset */, 1 /* initial=signalled */, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS, "created auto-reset event");
    st = ssdt_dispatch(SSDT_NtCreateSemaphore, (uint64_t)(uintptr_t)&h_sem,
                       0, 0, 0 /* initial=0 */, 1 /* max=1 */, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS, "created max-1 semaphore");
    hs[0] = h_ev;
    hs[1] = h_sem;
    st = ssdt_dispatch(SSDT_NtWaitForMultipleObjects, 2, (uint64_t)(uintptr_t)hs,
                       0 /* WaitAll */, 0, (uint64_t)(uintptr_t)&zero_to, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_TIMEOUT,
                   "WaitAll timed out when second object unready");
    /* Event must still be signalled (never provisionally consumed) */
    st = ssdt_dispatch(SSDT_NtWaitForSingleObject, (uint64_t)(uint32_t)h_ev,
                       0, (uint64_t)(uintptr_t)&zero_to, 0, 0, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                   "atomic WaitAll left ready auto-reset event unconsumed");
    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h_ev, 0, 0, 0, 0, 0);
    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h_sem, 0, 0, 0, 0, 0);
}

/* Regression: >255 same-priority PI donations (32-bit counter) and live
 * 9-mutex WaitAll sibling PI propagation (locked owner on 9th sibling). */
static void test_sched_pi_32bit_counter_and_waitall_chain(void)
{
    struct task *cur = task_current();
    struct thread *thr = thread_current();
    uint8_t saved_base = thr->sched_base_prio;
    uint32_t i;

    sched_set_thread_priority(cur->pid, thr->id, 25u);
    TEST_ASSERT_EQ(thr->sched_prio, 25u, "base priority set to 25");

    for (i = 0; i < 260u; i++) {
        TEST_ASSERT_EQ(thread_boost_sched_priority(cur->pid, thr->id, 5u), 1,
                       "PI donation registered beyond 255");
    }
    TEST_ASSERT_EQ(thr->sched_prio, 5u, "effective priority boosted to 5");

    for (i = 0; i < 255u; i++)
        thread_unboost_sched_priority(cur->pid, thr->id, 5u);
    TEST_ASSERT_EQ(thr->sched_prio, 5u,
                   "boost stays active after 255 unboosts with 5 donations remaining");

    for (i = 0; i < 5u; i++)
        thread_unboost_sched_priority(cur->pid, thr->id, 5u);
    TEST_ASSERT_EQ(thr->sched_prio, 25u,
                   "base priority restored after all 260 donations removed");

    /* Live 9-mutex WaitAll sibling propagation: subscriber attaches to 9
     * mutexes (0..7 unlocked, 8 locked by cur at prio 25). Raising subscriber
     * priority to 6 must propagate past all 8 unlocked siblings to mutex 8's
     * owner (cur), boosting cur from 25 to 6. */
    {
        mutex_t ms[9];
        struct thread fake_sub_thr;
        struct sched_wait_sub subs[9];

        memset(&fake_sub_thr, 0, sizeof(fake_sub_thr));
        fake_sub_thr.parent_task = cur->pid;
        fake_sub_thr.id = (thr->id + 1u) % THREAD_MAX; /* distinct from owner thr->id */
        fake_sub_thr.state = THREAD_BLOCKED;
        fake_sub_thr.sched_prio = 20u;
        fake_sub_thr.sched_base_prio = 20u;
        fake_sub_thr.wait_subs = subs;
        fake_sub_thr.wait_sub_count = 9u;
        fake_sub_thr.wait_subs_lock.flag = 0;

        for (i = 0; i < 9u; i++) {
            mutex_init(&ms[i], "pi9");
            memset(&subs[i], 0, sizeof(subs[i]));
            subs[i].thr = &fake_sub_thr;
        }
        mutex_lock(&ms[8]);
        for (i = 0; i < 9u; i++)
            mutex_sub_attach(&ms[i], &subs[i]);

        /* Subscriber's effective priority rises to 6 -> propagate to 9th sibling */
        fake_sub_thr.sched_prio = 6u;
        mutex_propagate_thread_pi(&fake_sub_thr, 8u);
        TEST_ASSERT_EQ(thr->sched_prio, 6u,
                       "9th WaitAll sibling owner inherited priority 6 past 8 unlocked siblings");

        /* Subscriber's priority drops back to 20 -> deboost propagates cleanly */
        fake_sub_thr.sched_prio = 20u;
        mutex_propagate_thread_pi(&fake_sub_thr, 8u);
        TEST_ASSERT_EQ(thr->sched_prio, 20u,
                       "9th WaitAll sibling owner deboosted to 20 when subscriber priority dropped");

        for (i = 0; i < 9u; i++)
            mutex_sub_detach(&ms[i], &subs[i]);
        fake_sub_thr.wait_subs = (struct sched_wait_sub *)0;
        fake_sub_thr.wait_sub_count = 0u;
        mutex_unlock(&ms[8]);
        TEST_ASSERT_EQ(thr->sched_prio, 25u,
                       "9th sibling owner priority restored after detach and unlock");

        /* Self-owned recursive subscriber produces ZERO self-donation */
        fake_sub_thr.id = thr->id;
        fake_sub_thr.sched_prio = 4u;
        fake_sub_thr.wait_subs = &subs[0];
        fake_sub_thr.wait_sub_count = 1u;
        mutex_lock(&ms[0]);
        mutex_sub_attach(&ms[0], &subs[0]);
        mutex_propagate_thread_pi(&fake_sub_thr, 8u);
        TEST_ASSERT_EQ(thr->sched_prio, 25u,
                       "self-owned recursive WaitAll subscriber produces zero self-donation");
        mutex_sub_detach(&ms[0], &subs[0]);
        fake_sub_thr.wait_subs = (struct sched_wait_sub *)0;
        fake_sub_thr.wait_sub_count = 0u;
        mutex_unlock(&ms[0]);
    }

    sched_set_thread_priority(cur->pid, thr->id, saved_base);
}

/* Regression: canonical PROCESS_OBJECT recovery after missing canonical pointer,
 * strict type-checked process handle resolution (rejecting non-process, closed,
 * and raw thread handles colliding with live PIDs), and tagged thread handles. */
static void test_sched_process_handle_resolution_and_canonical_obj(void)
{
    struct task *cur = task_current();
    PROCESS_OBJECT *po1, *po2;
    void *saved_canon;
    HANDLE h_ev = INVALID_HANDLE_VALUE;
    NTSTATUS st;

    /* Simulate transient ob_process_create alloc failure (ob_process_obj == NULL):
     * two lookups must install and return the exact same canonical object. */
    saved_canon = cur->ob_process_obj;
    cur->ob_process_obj = (void *)0;
    po1 = ob_process_get_or_create(cur);
    po2 = ob_process_get_or_create(cur);
    TEST_ASSERT(po1 != (PROCESS_OBJECT *)0, "canonical recovery allocated object");
    TEST_ASSERT(po1 == po2, "two lookups after transient OOM return identical canonical PROCESS_OBJECT");
    /* Restore original canonical object cleanly */
    if (cur->ob_process_obj == po1) {
        cur->ob_process_obj = saved_canon;
        ObDereferenceObject(po1); /* drop task-owned ref from test recovery */
    } else {
        cur->ob_process_obj = saved_canon;
    }
    if (po1)
        ObDereferenceObject(po1);
    if (po2)
        ObDereferenceObject(po2);

    /* Strict resolver rejects raw integer / thread handle (1 == live PID 1) */
    TEST_ASSERT(nt_resolve_process_handle((HANDLE)1) == (struct task *)0,
                "raw thread handle 1 never aliases live PID 1");

    /* Real SSDT_NtOpenThread -> SSDT_NtOpenThreadToken / Ex for thread 0
     * verifies tagged thread handles work across token operations and never
     * collide with OB process-handle slots 4, 8, 12. */
    {
        HANDLE h_thr0 = INVALID_HANDLE_VALUE;
        HANDLE h_tok = INVALID_HANDLE_VALUE;
        CLIENT_ID cid;
        cid.UniqueProcess = cur->pid;
        cid.UniqueThread  = 0;
        st = ssdt_dispatch(SSDT_NtOpenThread, (uint64_t)(uintptr_t)&h_thr0,
                           0, 0, (uint64_t)(uintptr_t)&cid, 0, 0);
        TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS,
                       "NtOpenThread opened tagged handle for thread 0");
        TEST_ASSERT(((uint32_t)h_thr0 & 0x40000000u) != 0u,
                    "NtOpenThread handle carries disjoint tag bit");
        TEST_ASSERT(nt_resolve_process_handle(h_thr0) == (struct task *)0,
                    "tagged thread handle never resolves as a process handle");
        st = ssdt_dispatch(SSDT_NtOpenThreadToken, (uint64_t)(uint32_t)h_thr0,
                           0x0008u /* TOKEN_QUERY */, 0,
                           (uint64_t)(uintptr_t)&h_tok, 0, 0);
        TEST_ASSERT(st == STATUS_SUCCESS || st == STATUS_NO_TOKEN,
                    "NtOpenThreadToken accepted tagged thread-0 handle (not STATUS_INVALID_HANDLE)");
        if (st == STATUS_SUCCESS && h_tok != INVALID_HANDLE_VALUE)
            (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h_tok, 0, 0, 0, 0, 0);
        h_tok = INVALID_HANDLE_VALUE;
        st = ssdt_dispatch(SSDT_NtOpenThreadTokenEx, (uint64_t)(uint32_t)h_thr0,
                           0x0008u /* TOKEN_QUERY */, 0, 0,
                           (uint64_t)(uintptr_t)&h_tok, 0);
        TEST_ASSERT(st == STATUS_SUCCESS || st == STATUS_NO_TOKEN,
                    "NtOpenThreadTokenEx accepted tagged thread-0 handle (not STATUS_INVALID_HANDLE)");
        if (st == STATUS_SUCCESS && h_tok != INVALID_HANDLE_VALUE)
            (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h_tok, 0, 0, 0, 0, 0);
    }

    /* Verify ob_process_abort_unpublished invalidates po->task on an
     * unpublished task slot so surviving caller handles never alias reuse. */
    {
        static struct task fake_unpub;
        PROCESS_OBJECT *po_unpub;
        memset(&fake_unpub, 0, sizeof(fake_unpub));
        fake_unpub.pid = TASK_MAX - 1u;
        fake_unpub.published = 0u;
        po_unpub = ob_process_get_or_create(&fake_unpub);
        TEST_ASSERT(po_unpub != (PROCESS_OBJECT *)0,
                    "created canonical PROCESS_OBJECT for unpublished test slot");
        if (po_unpub) {
            TEST_ASSERT(fake_unpub.ob_process_obj == po_unpub,
                        "unpublished task bound canonical PROCESS_OBJECT");
            ob_process_abort_unpublished(&fake_unpub);
            TEST_ASSERT(fake_unpub.ob_process_obj == (void *)0,
                        "abort_unpublished cleared task->ob_process_obj");
            TEST_ASSERT(po_unpub->task == (struct task *)0,
                        "abort_unpublished invalidated po->task against slot reuse");
            ObDereferenceObject(po_unpub); /* drop test reference */
        }
    }

    /* Non-process OB handle and closed OB handle both rejected */
    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&h_ev,
                       0, 0, 1, 0, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS, "created non-process event handle");
    TEST_ASSERT(nt_resolve_process_handle(h_ev) == (struct task *)0,
                "non-process OB handle rejected by nt_resolve_process_handle");
    (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)h_ev, 0, 0, 0, 0, 0);
    TEST_ASSERT(nt_resolve_process_handle(h_ev) == (struct task *)0,
                "closed OB handle never aliases a live PID");
}

/* Regression: failed named mutant creation under handle-table exhaustion leaves
 * no discoverable object in \BaseNamedObjects and retry grants initial_owner. */
static void test_sched_named_mutant_handle_exhaustion_rollback(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    uint32_t saved_limit = ht->handle_limit;
    void *found = (void *)0;
    HANDLE dummy = INVALID_HANDLE_VALUE;
    HANDLE h;
    NTSTATUS st;

    /* Ensure table is non-empty so handle_limit = ht->count (> 0) enforces quota */
    st = ssdt_dispatch(SSDT_NtCreateEvent, (uint64_t)(uintptr_t)&dummy,
                       0, 0, 1, 0, 0);
    TEST_ASSERT_EQ((uint32_t)st, (uint32_t)STATUS_SUCCESS, "seeded non-empty handle table");
    TEST_ASSERT(ht->count > 0u, "handle table count is non-zero before capping");

    /* Force handle-table exhaustion */
    ht->handle_limit = ht->count;
    h = NtCreateMutex(ht, "TestRollbackMutant", 1);
    TEST_ASSERT(h == INVALID_HANDLE_VALUE,
                "NtCreateMutex fails closed when handle table is full");
    TEST_ASSERT(ObLookupObjectByName("\\BaseNamedObjects\\TestRollbackMutant",
                                     ObpMutexType, 0, &found) != 0,
                "failed named mutant creation leaves no object in \\BaseNamedObjects");
    if (found)
        ObDereferenceObject(found);

    /* Restore quota and retry with initial_owner=1 */
    ht->handle_limit = saved_limit;
    h = NtCreateMutex(ht, "TestRollbackMutant", 1);
    TEST_ASSERT(h != INVALID_HANDLE_VALUE,
                "retry of named mutant succeeds after quota restored");
    if (h != INVALID_HANDLE_VALUE) {
        HANDLE_TABLE_ENTRY *entry = ObpLookupHandle(ht, h);
        TEST_ASSERT(entry && entry->object &&
                    mutex_held_by_current(&((MUTEX_OBJECT *)entry->object)->mutex),
                    "retry with initial_owner=1 grants initial ownership");
        mutex_unlock(&((MUTEX_OBJECT *)entry->object)->mutex);
        ObpFreeHandle(ht, h);
        {
            void *body = (void *)0;
            void *bno = (void *)0;
            if (ObLookupObjectByName("\\BaseNamedObjects\\TestRollbackMutant",
                                     ObpMutexType, 0, &body) == 0 && body) {
                ObMakeTemporaryObject(body);
                if (ObLookupObjectByName("\\BaseNamedObjects", ObpDirectoryType, 0,
                                         &bno) == 0 && bno) {
                    ObpRemoveFromDirectory(bno, body);
                    ObDereferenceObject(bno);
                }
                ObDereferenceObject(body);
            }
        }
    }
    if (dummy != INVALID_HANDLE_VALUE)
        (void)ssdt_dispatch(SSDT_NtClose, (uint64_t)(uint32_t)dummy, 0, 0, 0, 0, 0);
}

/* Regression: 513-mutex intact cycle across 9 threads (each of 8 edges carries
 * 64 multi-wait mutexes plus 1 closing edge = 513 mutexes > old 64 & 512 caps).
 * When an external priority-6 donor attaches to the closing mutex and then
 * withdraws while the cycle stays intact, intrusive pi_comp_next stripping
 * must cover ALL 513 mutexes and deboost every thread in the cycle back to 30. */
static void test_sched_unbounded_cyclic_pi_deboost(void)
{
    struct task *cur = task_current();
    event_t park_ev;
    int tids[9];
    mutex_t *m_chunks[65]; /* 64 chunks * 8 mutexes = 512 + 1 closing chunk */
    struct sched_wait_sub *sub_chunks[9]; /* 8 * 64 + 1 closing */
    uint32_t i, j, spins;
    int alloc_ok = 1;

    event_init(&park_ev, "pi513_park", EVENT_MANUAL_RESET, 0);
    memset(tids, 0, sizeof(tids));
    memset(m_chunks, 0, sizeof(m_chunks));
    memset(sub_chunks, 0, sizeof(sub_chunks));

    for (i = 0; i < 65u; i++) {
        m_chunks[i] = (mutex_t *)kmalloc(8u * sizeof(mutex_t));
        if (!m_chunks[i]) {
            alloc_ok = 0;
            break;
        }
        for (j = 0; j < 8u; j++)
            mutex_init(&m_chunks[i][j], "pi513_m");
    }
    for (i = 0; alloc_ok && i < 9u; i++) {
        uint32_t cnt = (i < 8u) ? 64u : 1u;
        sub_chunks[i] = (struct sched_wait_sub *)kmalloc(cnt * sizeof(struct sched_wait_sub));
        if (!sub_chunks[i]) {
            alloc_ok = 0;
            break;
        }
        memset(sub_chunks[i], 0, cnt * sizeof(struct sched_wait_sub));
    }
    if (!alloc_ok) {
        TEST_ASSERT(0, "513-mutex PI cycle test allocation succeeded");
        goto out_free;
    }

    for (i = 0; i < 9u; i++) {
        tids[i] = kthread_create(cyc_pi_wait_entry, (void *)&park_ev, 0);
        if (tids[i] <= 0) {
            TEST_ASSERT(0, "created 9 threads for 513-mutex PI cycle");
            goto out_join;
        }
    }

    for (spins = 0; spins < 1000u; spins++) {
        int all_parked = 1;
        for (i = 0; i < 9u; i++) {
            if (cur->threads[tids[i]].event_blocked_on != &park_ev) {
                all_parked = 0;
                break;
            }
        }
        if (all_parked)
            break;
        yield();
    }

    for (i = 0; i < 9u; i++)
        sched_set_thread_priority(cur->pid, (uint32_t)tids[i], 30u);

    /* Assign ownership: m_chunks[64][0] owned by tids[0];
     * for edge k=0..7, 64 mutexes m_chunks[k*8 + (j/8)][j%8] owned by tids[k+1]. */
    {
        mutex_t *m_back = &m_chunks[64][0];
        struct thread fake_donor;
        struct sched_wait_sub donor_sub;

        atomic_set(&m_back->locked, 1);
        m_back->owner_task = cur->pid;
        m_back->owner_thread = (uint32_t)tids[0];

        for (i = 0; i < 8u; i++) {
            struct thread *waiter = &cur->threads[tids[i]];
            waiter->wait_subs = sub_chunks[i];
            waiter->wait_sub_count = 64u;
            for (j = 0; j < 64u; j++) {
                mutex_t *mj = &m_chunks[i * 8u + (j / 8u)][j % 8u];
                atomic_set(&mj->locked, 1);
                mj->owner_task = cur->pid;
                mj->owner_thread = (uint32_t)tids[i + 1u];
                sub_chunks[i][j].thr = waiter;
                mutex_sub_attach(mj, &sub_chunks[i][j]);
            }
        }

        /* Close the cycle: tids[8] waits on m_back (owned by tids[0]). */
        cur->threads[tids[8]].wait_subs = sub_chunks[8];
        cur->threads[tids[8]].wait_sub_count = 1u;
        sub_chunks[8][0].thr = &cur->threads[tids[8]];
        mutex_sub_attach(m_back, &sub_chunks[8][0]);

        /* External donor at priority 6 boosts the entire 513-mutex cycle. */
        memset(&fake_donor, 0, sizeof(fake_donor));
        memset(&donor_sub, 0, sizeof(donor_sub));
        fake_donor.parent_task = 0xFFFFFFFEu;
        fake_donor.id = 0xFFFFFFFEu;
        fake_donor.state = THREAD_BLOCKED;
        fake_donor.sched_prio = 6u;
        fake_donor.sched_base_prio = 6u;
        donor_sub.thr = &fake_donor;
        mutex_sub_attach(m_back, &donor_sub);

        for (i = 0; i < 9u; i++) {
            TEST_ASSERT_EQ(cur->threads[tids[i]].sched_prio, 6u,
                           "513-mutex cycle thread inherited external donor priority 6");
        }

        /* Withdraw external donor while all 513 cycle edges remain intact. */
        mutex_sub_detach(m_back, &donor_sub);

        for (i = 0; i < 9u; i++) {
            TEST_ASSERT_EQ(cur->threads[tids[i]].sched_prio, 30u,
                           "513-mutex intact cycle deboosted cleanly back to base priority 30");
        }

        /* Teardown subs and fake locks cleanly. */
        mutex_sub_detach(m_back, &sub_chunks[8][0]);
        cur->threads[tids[8]].wait_subs = (struct sched_wait_sub *)0;
        cur->threads[tids[8]].wait_sub_count = 0u;
        for (i = 0; i < 8u; i++) {
            for (j = 0; j < 64u; j++) {
                mutex_t *mj = &m_chunks[i * 8u + (j / 8u)][j % 8u];
                mutex_sub_detach(mj, &sub_chunks[i][j]);
                atomic_set(&mj->locked, 0);
            }
            cur->threads[tids[i]].wait_subs = (struct sched_wait_sub *)0;
            cur->threads[tids[i]].wait_sub_count = 0u;
        }
        atomic_set(&m_back->locked, 0);
    }

out_join:
    event_set(&park_ev);
    for (i = 0; i < 9u; i++) {
        if (tids[i] > 0)
            (void)thread_join((uint32_t)tids[i]);
    }
out_free:
    for (i = 0; i < 9u; i++) {
        if (sub_chunks[i])
            kfree(sub_chunks[i]);
    }
    for (i = 0; i < 65u; i++) {
        if (m_chunks[i])
            kfree(m_chunks[i]);
    }
}

/* ============================================================================
 * Per-thread XSAVE / FPU / PKRU ownership regression tests
 * ============================================================================ */

static void test_fpu_load_xmm16(const uint8_t buf[256])
{
    __asm__ volatile (
        "movdqu   0(%0), %%xmm0\n\t"
        "movdqu  16(%0), %%xmm1\n\t"
        "movdqu  32(%0), %%xmm2\n\t"
        "movdqu  48(%0), %%xmm3\n\t"
        "movdqu  64(%0), %%xmm4\n\t"
        "movdqu  80(%0), %%xmm5\n\t"
        "movdqu  96(%0), %%xmm6\n\t"
        "movdqu 112(%0), %%xmm7\n\t"
        "movdqu 128(%0), %%xmm8\n\t"
        "movdqu 144(%0), %%xmm9\n\t"
        "movdqu 160(%0), %%xmm10\n\t"
        "movdqu 176(%0), %%xmm11\n\t"
        "movdqu 192(%0), %%xmm12\n\t"
        "movdqu 208(%0), %%xmm13\n\t"
        "movdqu 224(%0), %%xmm14\n\t"
        "movdqu 240(%0), %%xmm15\n\t"
        : : "r"(buf) : "memory");
}

static void test_fpu_store_xmm16(uint8_t buf[256])
{
    __asm__ volatile (
        "movdqu %%xmm0,    0(%0)\n\t"
        "movdqu %%xmm1,   16(%0)\n\t"
        "movdqu %%xmm2,   32(%0)\n\t"
        "movdqu %%xmm3,   48(%0)\n\t"
        "movdqu %%xmm4,   64(%0)\n\t"
        "movdqu %%xmm5,   80(%0)\n\t"
        "movdqu %%xmm6,   96(%0)\n\t"
        "movdqu %%xmm7,  112(%0)\n\t"
        "movdqu %%xmm8,  128(%0)\n\t"
        "movdqu %%xmm9,  144(%0)\n\t"
        "movdqu %%xmm10, 160(%0)\n\t"
        "movdqu %%xmm11, 176(%0)\n\t"
        "movdqu %%xmm12, 192(%0)\n\t"
        "movdqu %%xmm13, 208(%0)\n\t"
        "movdqu %%xmm14, 224(%0)\n\t"
        "movdqu %%xmm15, 240(%0)\n\t"
        : : "r"(buf) : "memory");
}

static void test_fpu_load_ymm16(const uint8_t buf[512])
{
    __asm__ volatile (
        "vmovdqu   0(%0), %%ymm0\n\t"
        "vmovdqu  32(%0), %%ymm1\n\t"
        "vmovdqu  64(%0), %%ymm2\n\t"
        "vmovdqu  96(%0), %%ymm3\n\t"
        "vmovdqu 128(%0), %%ymm4\n\t"
        "vmovdqu 160(%0), %%ymm5\n\t"
        "vmovdqu 192(%0), %%ymm6\n\t"
        "vmovdqu 224(%0), %%ymm7\n\t"
        "vmovdqu 256(%0), %%ymm8\n\t"
        "vmovdqu 288(%0), %%ymm9\n\t"
        "vmovdqu 320(%0), %%ymm10\n\t"
        "vmovdqu 352(%0), %%ymm11\n\t"
        "vmovdqu 384(%0), %%ymm12\n\t"
        "vmovdqu 416(%0), %%ymm13\n\t"
        "vmovdqu 448(%0), %%ymm14\n\t"
        "vmovdqu 480(%0), %%ymm15\n\t"
        : : "r"(buf) : "memory");
}

static void test_fpu_store_ymm16(uint8_t buf[512])
{
    __asm__ volatile (
        "vmovdqu %%ymm0,    0(%0)\n\t"
        "vmovdqu %%ymm1,   32(%0)\n\t"
        "vmovdqu %%ymm2,   64(%0)\n\t"
        "vmovdqu %%ymm3,   96(%0)\n\t"
        "vmovdqu %%ymm4,  128(%0)\n\t"
        "vmovdqu %%ymm5,  160(%0)\n\t"
        "vmovdqu %%ymm6,  192(%0)\n\t"
        "vmovdqu %%ymm7,  224(%0)\n\t"
        "vmovdqu %%ymm8,  256(%0)\n\t"
        "vmovdqu %%ymm9,  288(%0)\n\t"
        "vmovdqu %%ymm10, 320(%0)\n\t"
        "vmovdqu %%ymm11, 352(%0)\n\t"
        "vmovdqu %%ymm12, 384(%0)\n\t"
        "vmovdqu %%ymm13, 416(%0)\n\t"
        "vmovdqu %%ymm14, 448(%0)\n\t"
        "vmovdqu %%ymm15, 480(%0)\n\t"
        : : "r"(buf) : "memory");
}

static inline uint16_t test_fpu_read_fcw(void)
{
    uint16_t fcw = 0;
    __asm__ volatile ("fnstcw %0" : "=m"(fcw));
    return fcw;
}

static inline uint32_t test_fpu_read_mxcsr(void)
{
    uint32_t mxcsr = 0;
    __asm__ volatile ("stmxcsr %0" : "=m"(mxcsr));
    return mxcsr;
}

static inline void test_fpu_write_mxcsr(uint32_t mxcsr)
{
    __asm__ volatile ("ldmxcsr %0" : : "m"(mxcsr));
}

struct simd_iso_ctx {
    uint8_t  tag;
    uint32_t target_mxcsr;
    int64_t  x87_val;
    int      use_avx;
    uint32_t init_fcw;
    uint32_t init_mxcsr;
    uint32_t mismatches;
    uint32_t rounds_done;
    uint64_t fip_ref;
    uint64_t fdp_ref;
    uint64_t fip_after;
    uint64_t fdp_after;
    uint64_t fdp_expected;
    volatile uint32_t *turn;
    uint32_t my_turn;
    uint32_t rounds;
};

static void test_simd_yield_worker(void *arg)
{
    struct simd_iso_ctx *ctx = (struct simd_iso_ctx *)arg;
    uint8_t want_xmm[256] __attribute__((aligned(32)));
    uint8_t got_xmm[256]  __attribute__((aligned(32)));
    uint8_t want_ymm[512] __attribute__((aligned(32)));
    uint8_t got_ymm[512]  __attribute__((aligned(32)));
    uint8_t fxbuf[512]    __attribute__((aligned(16)));
    uint32_t i, r;
    int64_t x87_in = ctx->x87_val;
    int64_t x87_out = 0;

    /* First FP/SIMD instructions trigger #NM: verify clean architectural defaults */
    ctx->init_fcw   = (uint32_t)test_fpu_read_fcw();
    ctx->init_mxcsr = test_fpu_read_mxcsr();
    ctx->mismatches = 0;
    ctx->rounds_done = 0;
    ctx->fdp_expected = (uint64_t)(uintptr_t)&x87_in;

    for (i = 0; i < 256u; i++)
        want_xmm[i] = (uint8_t)((ctx->tag ^ (i * 13u + 7u)) & 0xFFu);
    for (i = 0; i < 512u; i++)
        want_ymm[i] = (uint8_t)((ctx->tag ^ (i * 29u + 11u)) & 0xFFu);

    test_fpu_write_mxcsr(ctx->target_mxcsr);
    /* Execute x87 memory load at high canonical kernel address (> 4 GiB) and
     * immediately snapshot FIP/FDP as a platform-portable reference (QEMU TCG
     * writes 0 for FIP/FDP; KVM/bare-metal expose full 64-bit pointers). */
    __asm__ volatile ("fildq %0" : : "m"(x87_in));
    memset(fxbuf, 0, sizeof(fxbuf));
    __asm__ volatile ("fxsave64 %0" : "=m"(fxbuf[0]) : : "memory");
    ctx->fip_ref = *(const uint64_t *)(fxbuf + 8);
    ctx->fdp_ref = *(const uint64_t *)(fxbuf + 16);

    if (ctx->use_avx)
        test_fpu_load_ymm16(want_ymm);
    else
        test_fpu_load_xmm16(want_xmm);

    for (r = 0; r < ctx->rounds; r++) {
        uint32_t spins = 0;
        while (__atomic_load_n(ctx->turn, __ATOMIC_ACQUIRE) != ctx->my_turn &&
               spins < 5000u) {
            yield();
            spins++;
        }

        if (ctx->use_avx) {
            test_fpu_store_ymm16(got_ymm);
            for (i = 0; i < 512u; i++) {
                if (got_ymm[i] != want_ymm[i]) {
                    ctx->mismatches++;
                    break;
                }
            }
        } else {
            test_fpu_store_xmm16(got_xmm);
            for (i = 0; i < 256u; i++) {
                if (got_xmm[i] != want_xmm[i]) {
                    ctx->mismatches++;
                    break;
                }
            }
        }

        if (test_fpu_read_mxcsr() != ctx->target_mxcsr)
            ctx->mismatches++;
        if (test_fpu_read_fcw() != 0x037Fu)
            ctx->mismatches++;

        ctx->rounds_done++;
        __atomic_store_n(ctx->turn, ctx->my_turn ^ 1u, __ATOMIC_RELEASE);
        yield();
    }

    memset(fxbuf, 0, sizeof(fxbuf));
    __asm__ volatile ("fxsave64 %0" : "=m"(fxbuf[0]) : : "memory");
    ctx->fip_after = *(const uint64_t *)(fxbuf + 8);
    ctx->fdp_after = *(const uint64_t *)(fxbuf + 16);

    __asm__ volatile ("fistpq %0" : "=m"(x87_out));
    if (x87_out != x87_in)
        ctx->mismatches++;
    thread_exit(0);
}

static void test_sched_per_thread_simd_isolation_yield(void)
{
    extern struct cpu_features g_cpu;
    volatile uint32_t turn = 0;
    struct simd_iso_ctx a, b;
    int use_avx = (cpu_has(CPU_FEATURE_AVX) && (g_cpu.xcr0_active & 0x6ULL) == 0x6ULL) ? 1 : 0;
    int tid_a, tid_b;

    /* Dirty the parent's own MXCSR so we prove children start from clean 0x1F80,
     * never inheriting their creator's modified state. */
    uint32_t saved_mxcsr = test_fpu_read_mxcsr();
    test_fpu_write_mxcsr(0x7F80u);

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.tag = 0xA5u; a.target_mxcsr = 0x3F80u; a.x87_val = 0x112233445566LL;
    a.use_avx = use_avx; a.turn = &turn; a.my_turn = 0; a.rounds = 12u;

    b.tag = 0x5Au; b.target_mxcsr = 0x5F80u; b.x87_val = 0x5566778899AALL;
    b.use_avx = use_avx; b.turn = &turn; b.my_turn = 1; b.rounds = 12u;

    tid_a = kthread_create(test_simd_yield_worker, &a, 0);
    tid_b = kthread_create(test_simd_yield_worker, &b, 0);
    TEST_ASSERT(tid_a > 0 && tid_b > 0, "created two sibling SIMD yield threads");

    if (tid_a > 0)
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_a), 0u, "sibling A exited cleanly");
    if (tid_b > 0)
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_b), 0u, "sibling B exited cleanly");

    /* Restore parent MXCSR */
    test_fpu_write_mxcsr(saved_mxcsr);

    TEST_ASSERT_EQ((uint64_t)a.init_fcw, 0x037Fu, "sibling A started with clean FCW 0x037F");
    TEST_ASSERT_EQ((uint64_t)a.init_mxcsr, 0x1F80u, "sibling A started with clean MXCSR 0x1F80");
    TEST_ASSERT_EQ((uint64_t)b.init_fcw, 0x037Fu, "sibling B started with clean FCW 0x037F");
    TEST_ASSERT_EQ((uint64_t)b.init_mxcsr, 0x1F80u, "sibling B started with clean MXCSR 0x1F80");
    TEST_ASSERT_EQ((uint64_t)a.rounds_done, 12u, "sibling A completed all 12 yield rounds");
    TEST_ASSERT_EQ((uint64_t)b.rounds_done, 12u, "sibling B completed all 12 yield rounds");
    TEST_ASSERT_EQ((uint64_t)a.mismatches, 0u, "sibling A XMM0-15/YMM/MXCSR/x87 intact across yields");
    TEST_ASSERT_EQ((uint64_t)b.mismatches, 0u, "sibling B XMM0-15/YMM/MXCSR/x87 intact across yields");
    /* Compare post-switch FIP/FDP against immediate pre-switch reference;
     * verify upper 32 bits on platforms that expose non-zero FIP/FDP (KVM/HW). */
    TEST_ASSERT_EQ(a.fip_after, a.fip_ref,
                   "sibling A x87 FIP matched pre-switch reference across yields");
    TEST_ASSERT_EQ(b.fip_after, b.fip_ref,
                   "sibling B x87 FIP matched pre-switch reference across yields");
    TEST_ASSERT_EQ(a.fdp_after, a.fdp_ref,
                   "sibling A x87 FDP matched pre-switch reference across yields");
    TEST_ASSERT_EQ(b.fdp_after, b.fdp_ref,
                   "sibling B x87 FDP matched pre-switch reference across yields");
    if (a.fip_ref != 0u)
        TEST_ASSERT((a.fip_after >> 32) != 0u, "sibling A full 64-bit x87 FIP upper half preserved");
    if (b.fip_ref != 0u)
        TEST_ASSERT((b.fip_after >> 32) != 0u, "sibling B full 64-bit x87 FIP upper half preserved");
    if (a.fdp_ref != 0u)
        TEST_ASSERT_EQ(a.fdp_after, a.fdp_expected, "sibling A full 64-bit x87 FDP preserved");
    if (b.fdp_ref != 0u)
        TEST_ASSERT_EQ(b.fdp_after, b.fdp_expected, "sibling B full 64-bit x87 FDP preserved");
    {
        int a_obs = (a.fip_ref != 0u && a.fdp_ref != 0u);
        int b_obs = (b.fip_ref != 0u && b.fdp_ref != 0u);
        int a_any = (a.fip_ref != 0u || a.fdp_ref != 0u);
        int b_any = (b.fip_ref != 0u || b.fdp_ref != 0u);
        int a_ref_ok = (a.fip_after == a.fip_ref && a.fdp_after == a.fdp_ref &&
                        (a.fip_ref == 0u || (a.fip_after >> 32) != 0u) &&
                        (a.fdp_ref == 0u || a.fdp_after == a.fdp_expected));
        int b_ref_ok = (b.fip_after == b.fip_ref && b.fdp_after == b.fdp_ref &&
                        (b.fip_ref == 0u || (b.fip_after >> 32) != 0u) &&
                        (b.fdp_ref == 0u || b.fdp_after == b.fdp_expected));
        const char *verdict = (a_obs && b_obs && a_ref_ok && b_ref_ok)
                                  ? "full-64bit-verified"
                                  : ((!a_ref_ok || !b_ref_ok) ? "mismatch"
                                     : ((!a_any && !b_any) ? "tcg-zero-omitted" : "partial-observability"));
        klog(LOG_INFO, "sched",
             "x87 64-bit FIP/FDP check: A(fip=0x%lx fdp=0x%lx) B(fip=0x%lx fdp=0x%lx) (%s)",
             a.fip_ref, a.fdp_ref, b.fip_ref, b.fdp_ref, verdict);
    }
}

struct simd_preempt_ctx {
    uint8_t  tag;
    uint32_t id;
    uint32_t target_mxcsr;
    int      use_avx;
    uint32_t mismatches;
    uint32_t ticks_seen;
    uint32_t reached_barrier;
    uint32_t timed_out;
    volatile uint32_t *both_ready;
    volatile uint32_t *last_owner;
    volatile uint32_t *alternations;
    volatile uint32_t *workers_done;
};

/* The time a thread waited, of which one look counts 10 ms at most. A busy host
 * stops the CPU for longer than these waits last: the clock counts that, but no
 * tick came that could have run the other thread (1 of 12 suites at load 20,
 * 2026-12-27). It needs no tick, so it ends when the timer has stopped too. */
struct simd_wait { uint64_t last, waited; };

static int simd_wait_over(struct simd_wait *w, uint64_t now, uint32_t ms)
{
    uint64_t d = now - w->last;

    w->waited += d < 10000000u ? d : 10000000u;
    w->last = now;
    return w->waited >= (uint64_t)ms * 1000000u;
}

static void test_simd_preempt_worker(void *arg)
{
    struct simd_preempt_ctx *ctx = (struct simd_preempt_ctx *)arg;
    uint8_t want_xmm[256] __attribute__((aligned(32)));
    uint8_t got_xmm[256]  __attribute__((aligned(32)));
    uint8_t want_ymm[512] __attribute__((aligned(32)));
    uint8_t got_ymm[512]  __attribute__((aligned(32)));
    uint64_t start_tick;
    struct simd_wait wait;
    uint32_t i;

    for (i = 0; i < 256u; i++)
        want_xmm[i] = (uint8_t)((ctx->tag ^ (i * 17u + 3u)) & 0xFFu);
    for (i = 0; i < 512u; i++)
        want_ymm[i] = (uint8_t)((ctx->tag ^ (i * 31u + 5u)) & 0xFFu);

    ctx->mismatches = 0;
    ctx->ticks_seen = 0;
    ctx->reached_barrier = 0;
    ctx->timed_out = 0;

    test_fpu_write_mxcsr(ctx->target_mxcsr);
    if (ctx->use_avx)
        test_fpu_load_ymm16(want_ymm);
    else
        test_fpu_load_xmm16(want_xmm);

    __atomic_fetch_add(ctx->both_ready, 1u, __ATOMIC_ACQ_REL);
    /* Wait until both siblings are loaded: bounded by BOTH a 500 ms
     * deadline AND an interrupt-independent spin cap so a stalled timer cannot
     * hang the boot test runner. */
    wait = (struct simd_wait){ uptime_ns(), 0 };
    {
        uint32_t bspins = 0;
        while (__atomic_load_n(ctx->both_ready, __ATOMIC_ACQUIRE) < 2u) {
            if (simd_wait_over(&wait, uptime_ns(), 500u) || ++bspins >= 16000000u) {
                ctx->timed_out = 1u;
                __atomic_fetch_add(ctx->workers_done, 1u, __ATOMIC_ACQ_REL);
                thread_exit(0);
            }
            __asm__ volatile ("pause");
        }
    }
    ctx->reached_barrier = 1u;

    /* Spin WITHOUT calling yield() across >= 12 timer ticks (> 2x SCHED_QUANTUM)
     * and record involuntary alternations between A and B. Both a monotonic
     * deadline and an interrupt-independent spin cap prevent hangs if ticks stall. */
    start_tick = system_get_ticks();
    wait = (struct simd_wait){ uptime_ns(), 0 };
    {
        uint32_t mspins = 0;
        uint64_t last_tick = start_tick;
        int first_sample = 1;
        for (;;) {
            uint64_t now_ticks = system_get_ticks();
            /* Snapshot/compare SIMD state and track alternations only on tick
             * transitions (or first sample) so a stalled clock cannot burn
             * billions of redundant byte comparisons before the spin cap. */
            if (first_sample || now_ticks != last_tick) {
                uint32_t prev = __atomic_exchange_n(ctx->last_owner, ctx->id, __ATOMIC_ACQ_REL);
                first_sample = 0;
                last_tick = now_ticks;
                if (prev != 0u && prev != ctx->id)
                    __atomic_fetch_add(ctx->alternations, 1u, __ATOMIC_ACQ_REL);

                if (ctx->use_avx) {
                    test_fpu_store_ymm16(got_ymm);
                    for (i = 0; i < 512u; i++) {
                        if (got_ymm[i] != want_ymm[i]) {
                            ctx->mismatches++;
                            break;
                        }
                    }
                } else {
                    test_fpu_store_xmm16(got_xmm);
                    for (i = 0; i < 256u; i++) {
                        if (got_xmm[i] != want_xmm[i]) {
                            ctx->mismatches++;
                            break;
                        }
                    }
                }
                if (test_fpu_read_mxcsr() != ctx->target_mxcsr)
                    ctx->mismatches++;
            }
            if (now_ticks - start_tick >= 12u &&
                __atomic_load_n(ctx->alternations, __ATOMIC_ACQUIRE) >= 2u) {
                ctx->ticks_seen = (uint32_t)(now_ticks - start_tick);
                break;
            }
            if (simd_wait_over(&wait, uptime_ns(), 1000u) || ++mspins >= 16000000u) {
                ctx->ticks_seen = (uint32_t)(now_ticks - start_tick);
                ctx->timed_out = 1u;
                break;
            }
            __asm__ volatile ("pause");
        }
    }
    __atomic_fetch_add(ctx->workers_done, 1u, __ATOMIC_ACQ_REL);
    thread_exit(0);
}

static void test_sched_per_thread_simd_isolation_preempt(void)
{
    extern struct cpu_features g_cpu;
    struct task *cur = task_current();
    volatile uint32_t both_ready = 0;
    volatile uint32_t last_owner = 0;
    volatile uint32_t alternations = 0;
    volatile uint32_t workers_done = 0;
    struct simd_preempt_ctx a, b;
    int use_avx = (cpu_has(CPU_FEATURE_AVX) && (g_cpu.xcr0_active & 0x6ULL) == 0x6ULL) ? 1 : 0;
    int tid_a, tid_b;
    struct simd_wait wait = { 0, 0 };

    TEST_ASSERT(!simd_wait_over(&wait, 5000000000u, 500u), "a host pause of 5 s ends no wait of 500 ms");
    TEST_ASSERT(simd_wait_over(&(struct simd_wait){ 0, 495000000u }, 5000000u, 500u), "500 ms without a tick do");

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.tag = 0xC3u; a.id = 1u; a.target_mxcsr = 0x3F80u; a.use_avx = use_avx;
    a.both_ready = &both_ready; a.last_owner = &last_owner;
    a.alternations = &alternations; a.workers_done = &workers_done;
    b.tag = 0x3Cu; b.id = 2u; b.target_mxcsr = 0x5F80u; b.use_avx = use_avx;
    b.both_ready = &both_ready; b.last_owner = &last_owner;
    b.alternations = &alternations; b.workers_done = &workers_done;

    /* Enable preemption while workers run, rendezvous on an atomic completion
     * counter (never calling thread_join under preemption to avoid its
     * unsynchronized check-then-block lost-wakeup window), then disable
     * preemption before reaping the dead workers. */
    scheduler_enable();
    tid_a = kthread_create(test_simd_preempt_worker, &a, 0);
    tid_b = kthread_create(test_simd_preempt_worker, &b, 0);
    TEST_ASSERT(tid_a > 0 && tid_b > 0, "created two sibling SIMD preempt threads");

    if (tid_a > 0 && tid_b > 0) {
        uint32_t rspins = 0;
        wait = (struct simd_wait){ uptime_ns(), 0 };
        while (__atomic_load_n(&workers_done, __ATOMIC_ACQUIRE) < 2u &&
               !simd_wait_over(&wait, uptime_ns(), 2000u) && ++rspins < 32000000u)
            __asm__ volatile ("pause");
    }
    scheduler_disable();

    /* Let each finished worker reach THREAD_DEAD via cooperative yields, then reap. */
    if (tid_a > 0) {
        uint32_t spins = 0;
        while (cur->threads[tid_a].state != THREAD_DEAD && spins < 2000u) {
            yield();
            spins++;
        }
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_a), 0u, "preempt sibling A exited cleanly");
    }
    if (tid_b > 0) {
        uint32_t spins = 0;
        while (cur->threads[tid_b].state != THREAD_DEAD && spins < 2000u) {
            yield();
            spins++;
        }
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_b), 0u, "preempt sibling B exited cleanly");
    }

    TEST_ASSERT_EQ((uint64_t)a.reached_barrier, 1u, "preempt sibling A reached readiness barrier");
    TEST_ASSERT_EQ((uint64_t)b.reached_barrier, 1u, "preempt sibling B reached readiness barrier");
    TEST_ASSERT_EQ((uint64_t)a.timed_out, 0u, "preempt sibling A completed within deadline");
    TEST_ASSERT_EQ((uint64_t)b.timed_out, 0u, "preempt sibling B completed within deadline");
    TEST_ASSERT(a.ticks_seen >= 12u && b.ticks_seen >= 12u,
                "both preempt siblings ran across >= 12 timer ticks without yielding");
    TEST_ASSERT(__atomic_load_n(&alternations, __ATOMIC_ACQUIRE) >= 2u,
                "observed >= 2 involuntary preemptive switches between SIMD siblings");
    TEST_ASSERT_EQ((uint64_t)a.mismatches, 0u, "sibling A XMM0-15/YMM/MXCSR intact across timer preemption");
    TEST_ASSERT_EQ((uint64_t)b.mismatches, 0u, "sibling B XMM0-15/YMM/MXCSR intact across timer preemption");
}

struct nm_fail_ctx {
    event_t   go_ev;
    event_t   enter_ev;
    volatile uint32_t mapped_flag;
    volatile uint32_t reached_after;
    uint32_t  init_fcw;
    uint32_t  init_mxcsr;
    uint32_t  fpu_used_after;
    uint64_t  area_after;
    uintptr_t r3_root_phys;
    uintptr_t r3_code_phys;
    uintptr_t r3_stack_phys;
};

static void test_nm_alloc_fail_worker(void *arg)
{
    struct nm_fail_ctx *ctx = (struct nm_fail_ctx *)arg;
    event_wait(&ctx->go_ev);
    ctx->init_fcw   = (uint32_t)test_fpu_read_fcw();
    ctx->init_mxcsr = test_fpu_read_mxcsr();
    ctx->fpu_used_after = thread_current()->fpu_used;
    ctx->area_after = (uint64_t)(uintptr_t)thread_current()->xsave_area;
    __atomic_store_n(&ctx->reached_after, 1u, __ATOMIC_RELEASE);
    thread_exit(0);
}

static struct nm_fail_ctx * volatile s_nm_main_ctx = (struct nm_fail_ctx *)0;

static void test_nm_main_fail_task(void)
{
    struct nm_fail_ctx *ctx = __atomic_load_n(&s_nm_main_ctx, __ATOMIC_ACQUIRE);
    if (ctx) {
        event_wait(&ctx->go_ev);
        (void)test_fpu_read_mxcsr();
        __atomic_store_n(&ctx->reached_after, 1u, __ATOMIC_RELEASE);
    }
    task_exit(0);
}

/* Ring-3 first-use #NM OOM task: maps 1 user RX code page + 1 user RW stack
 * page into a private PML4 and enters CPL 3 via iretq. The user stub executes
 * `stmxcsr -8(%rsp)` (triggering ring-3 #NM); if nm_handler failed to terminate
 * the task, it would execute SYS_EXIT(0) and return 0 instead of -1. */
static void test_nm_ring3_fail_task(void)
{
    static const uint8_t ucode[] = {
        0x0Fu, 0xAEu, 0x5Cu, 0x24u, 0xF8u, /* stmxcsr -8(%rsp) -> #NM in CPL 3 */
        0xB8u, 0x03u, 0x00u, 0x00u, 0x00u, /* mov $3, %eax (SYS_EXIT) */
        0x31u, 0xFFu,                       /* xor %edi, %edi (status 0) */
        0xCDu, 0x80u                        /* int $0x80 */
    };
    struct nm_fail_ctx *ctx = __atomic_load_n(&s_nm_main_ctx, __ATOMIC_ACQUIRE);
    struct task *self = task_current();
    uintptr_t root, code_phys, stack_phys;
    uint8_t *code_va;
    uint32_t i;

    if (!ctx || !self)
        task_exit(-2);

    event_wait(&ctx->go_ev);

    root = vmm_create_user_pml4();
    if (!root)
        task_exit(-3);
    code_phys = pmm_alloc_frame();
    stack_phys = pmm_alloc_frame();
    if (!code_phys || !stack_phys) {
        if (code_phys) pmm_free_frame(code_phys);
        if (stack_phys) pmm_free_frame(stack_phys);
        vmm_destroy_user_pml4(root);
        task_exit(-4);
    }

    code_va = (uint8_t *)mm_phys_to_hhdm(code_phys);
    for (i = 0; i < sizeof(ucode); i++)
        code_va[i] = ucode[i];

    /* Transfer both user frames to the private PML4 with VMM_FLAG_PAGE_OWNED so
     * vmm_destroy_user_pml4() reclaims them at task_cleanup(). */
    if (vmm_map_user_leaf(root, 0x800000ULL, code_phys,
                          VMM_USER_RO | VMM_FLAG_PAGE_OWNED) != 0) {
        pmm_free_frame(code_phys);
        pmm_free_frame(stack_phys);
        vmm_destroy_user_pml4(root);
        task_exit(-5);
    }
    if (vmm_map_user_leaf(root, 0x8FC000ULL, stack_phys,
                          VMM_USER_RW | VMM_FLAG_PAGE_OWNED) != 0) {
        pmm_free_frame(stack_phys);
        vmm_destroy_user_pml4(root);
        task_exit(-5);
    }

    ctx->r3_root_phys  = root;
    ctx->r3_code_phys  = code_phys;
    ctx->r3_stack_phys = stack_phys;
    self->cr3 = root;
    /* Let parent verify live PMM ownership and arm locked PMM release tracking
     * before entering CPL 3 and triggering #NM OOM teardown. */
    __atomic_store_n(&ctx->mapped_flag, 1u, __ATOMIC_RELEASE);
    event_wait(&ctx->enter_ev);
    /* Build the complete IRETQ frame under CLI before SWAPGS so SWAPGS sits
     * immediately adjacent to IRETQ (matching isr_stubs.asm return ordering). */
    __asm__ volatile (
        "cli\n\t"
        "mov %[cr3], %%cr3\n\t"
        "pushq $0x1B\n\t"         /* SS  = GDT_USER_DATA | 3 */
        "pushq $0x8FD000\n\t"     /* RSP = top of user stack page */
        "pushq $0x202\n\t"        /* RFLAGS = IF set */
        "pushq $0x23\n\t"         /* CS  = GDT_USER_CODE | 3 */
        "pushq $0x800000\n\t"     /* RIP = user stub */
        "swapgs\n\t"
        "iretq\n\t"
        : : [cr3] "r"(root) : "memory");
    __builtin_unreachable();
}

static void test_sched_xsave_alloc_failure_fail_closed(void)
{
    struct task *cur = task_current();
    uint8_t parent_want[256] __attribute__((aligned(32)));
    uint8_t parent_got[256]  __attribute__((aligned(32)));
    struct nm_fail_ctx c_fail, c_retry, c_main;
    uint32_t i, diff = 0;
    int tid, cpid;
    int32_t status = 0;

    for (i = 0; i < 256u; i++)
        parent_want[i] = (uint8_t)(0xE0u ^ (i * 7u));
    test_fpu_load_xmm16(parent_want);

    TEST_ASSERT_EQ((int64_t)klog_watch_expect_thread(
                       "sched", "nm_handler: XSAVE alloc failed",
                       (const void *)0, __FILE__, __LINE__),
                   (int64_t)KLOG_WATCH_ERR_ARG,
                   "klog_watch_expect_thread rejects NULL target thread");

    /* Negative context and hit-accounting checks for thread-scoped klog_watch
     * using distinct owner (&threads[0]), target (&threads[1]), and unrelated
     * sibling (&threads[2]) threads via klog_watch_fx_probe_from(). */
    {
        struct klog_watch_state *fx =
            (struct klog_watch_state *)kmalloc(sizeof(struct klog_watch_state));
        TEST_ASSERT(fx != (struct klog_watch_state *)0,
                    "allocated klog_watch_state fixture for thread-scoped tests");
        if (fx) {
            struct klog_watch_ctx fr;
            klog_watch_fx_init(fx);
            klog_watch_fx_run_begin(fx);
            klog_watch_fx_suite_begin(fx);
            fx->owner.valid  = 1;
            fx->owner.cpu    = 0;
            fx->owner.task   = cur;
            fx->owner.thread = &cur->threads[0];
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_expect(
                               fx, "sched", "nm_handler: XSAVE alloc failed",
                               __FILE__, __LINE__),
                           (int64_t)KLOG_WATCH_OK,
                           "registered fixture expectation for thread-scoped probe");
            fx->report.expects[0].target_thread = &cur->threads[1];

            memset(&fr, 0, sizeof(fr));
            fr.valid  = 1;
            fr.cpu    = 0;
            fr.task   = cur;
            fr.irql   = PASSIVE_LEVEL;

            /* Unrelated sibling on same CPU must be rejected. */
            fr.thread = &cur->threads[2];
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects unrelated sibling on same CPU");
            /* Suite owner itself must be rejected when target_thread is distinct. */
            fr.thread = &cur->threads[0];
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects owner thread when target differs");
            /* Target thread on another CPU must be rejected. */
            fr.thread = &cur->threads[1];
            fr.cpu = 1;
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects other CPU");
            /* Target thread in asynchronous ISR, DPC, or elevated IRQL must be rejected. */
            fr.cpu = 0; fr.in_isr = 1;
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects asynchronous ISR");
            fr.in_isr = 0; fr.in_dpc = 1;
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects DPC");
            fr.in_dpc = 0; fr.irql = HIGH_LEVEL;
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects elevated IRQL");
            /* First exact synchronous emission from target thread matches and increments hits. */
            fr.irql = PASSIVE_LEVEL;
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           1, "thread-scoped expect matches exact target thread synchronously");
            TEST_ASSERT_EQ((uint64_t)fx->report.expects[0].hits, 1u,
                           "thread-scoped expect recorded single hit on first match");
            /* Second identical emission from target thread must be rejected (one-shot). */
            TEST_ASSERT_EQ((int64_t)klog_watch_fx_probe_from(
                               fx, &fr, 0, LOG_ERROR, "sched",
                               "nm_handler: XSAVE alloc failed"),
                           0, "thread-scoped expect rejects repeated emission after one-shot hit");
            TEST_ASSERT_EQ((uint64_t)fx->report.expects[0].hits, 1u,
                           "thread-scoped expect hits stayed 1 after repeated emission");
            kfree(fx);
        }
    }

    /* Case 1: secondary thread hits definitive XSAVE OOM -> fails closed on a
     * single attempt without repeating a full PMM scan with IRQs disabled. */
    memset(&c_fail, 0, sizeof(c_fail));
    event_init(&c_fail.go_ev, "nm_fail_go", EVENT_MANUAL_RESET, 0);
    tid = kthread_create(test_nm_alloc_fail_worker, &c_fail, 0);
    TEST_ASSERT(tid > 0, "created #NM allocation-failure worker");
    if (tid > 0) {
        uint64_t att0 = sched_test_xsave_alloc_attempts();
        TEST_ASSERT_EQ((uint64_t)klog_watch_expect_thread(
                           "sched", "nm_handler: XSAVE alloc failed",
                           &cur->threads[tid], __FILE__, __LINE__),
                       (uint64_t)KLOG_WATCH_OK,
                       "registered thread-scoped #NM LOG_ERROR expectation for worker");
        sched_test_fail_next_xsave_alloc(&cur->threads[tid], 1u);
        event_set(&c_fail.go_ev);
        status = thread_join((uint32_t)tid);
        TEST_ASSERT_EQ((uint64_t)sched_test_xsave_fail_remaining(), 0u,
                       "#NM XSAVE failure injection was consumed by target worker");
        TEST_ASSERT_EQ(sched_test_xsave_alloc_attempts() - att0, 1u,
                       "#NM definitive OOM did not repeat a redundant PMM scan");
        sched_test_fail_next_xsave_alloc((struct thread *)0, 0u);
    }
    TEST_ASSERT_EQ((uint64_t)(uint32_t)status, (uint64_t)(uint32_t)(-1),
                   "nm_handler failed closed with exit status -1 on XSAVE OOM");
    TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&c_fail.reached_after, __ATOMIC_ACQUIRE), 0u,
                   "faulting thread never resumed on stale FPU registers");

    test_fpu_store_xmm16(parent_got);
    for (i = 0; i < 256u; i++) {
        if (parent_got[i] != parent_want[i])
            diff++;
    }
    TEST_ASSERT_EQ((uint64_t)diff, 0u,
                   "parent XMM0-15 registers uncorrupted after child #NM OOM");

    /* Case 2: subsequent worker after OOM clears succeeds cleanly on first #NM
     * with clean FCW/MXCSR and valid per-thread ownership. */
    memset(&c_retry, 0, sizeof(c_retry));
    event_init(&c_retry.go_ev, "nm_retry_go", EVENT_MANUAL_RESET, 0);
    tid = kthread_create(test_nm_alloc_fail_worker, &c_retry, 0);
    TEST_ASSERT(tid > 0, "created #NM recovery worker");
    if (tid > 0) {
        uint64_t att0 = sched_test_xsave_alloc_attempts();
        event_set(&c_retry.go_ev);
        status = thread_join((uint32_t)tid);
        TEST_ASSERT_EQ(sched_test_xsave_alloc_attempts() - att0, 1u,
                       "recovery worker allocated XSAVE in a single PMM attempt");
    }
    TEST_ASSERT_EQ((uint64_t)(uint32_t)status, 0u, "recovery worker exited cleanly");
    TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&c_retry.reached_after, __ATOMIC_ACQUIRE), 1u,
                   "recovery worker resumed after clean XSAVE allocation");
    TEST_ASSERT_EQ((uint64_t)c_retry.init_fcw, 0x037Fu, "recovery loaded clean FCW 0x037F");
    TEST_ASSERT_EQ((uint64_t)c_retry.init_mxcsr, 0x1F80u, "recovery loaded clean MXCSR 0x1F80");
    TEST_ASSERT_EQ((uint64_t)c_retry.fpu_used_after, 1u, "recovery marked fpu_used=1");
    TEST_ASSERT(c_retry.area_after != 0u, "recovery allocated valid XSAVE area");

    /* Case 3: isolated child task main thread (tid 0, pid > 0) hits real PMM
     * allocator failure (not wrapper short-circuit) -> fails closed via
     * task_exit(-1) in exactly one PMM attempt without a redundant scan. */
    {
        uint32_t tasks_before = task_count();
        uint64_t att0 = 0u, inj0 = 0u;
        memset(&c_main, 0, sizeof(c_main));
        event_init(&c_main.go_ev, "nm_main_go", EVENT_MANUAL_RESET, 0);
        __atomic_store_n(&s_nm_main_ctx, &c_main, __ATOMIC_RELEASE);
        cpid = task_create(test_nm_main_fail_task, "nm_oom_main");
        TEST_ASSERT(cpid > 0, "created isolated child task for main-thread #NM OOM");
        TEST_ASSERT_EQ((uint64_t)task_count(), (uint64_t)(tasks_before + 1u),
                       "child task allocated one tail slot");
        if (cpid > 0) {
            struct task *ct = task_get_by_pid((uint32_t)cpid);
            TEST_ASSERT(ct != (struct task *)0, "resolved child task pointer");
            att0 = sched_test_xsave_alloc_attempts();
            inj0 = pmm_alloc_fail_injections_triggered();
            if (ct) {
                TEST_ASSERT_EQ((uint64_t)klog_watch_expect_thread(
                                   "sched", "nm_handler: XSAVE alloc failed",
                                   &ct->threads[0], __FILE__, __LINE__),
                               (uint64_t)KLOG_WATCH_OK,
                               "registered thread-scoped #NM LOG_ERROR expectation for child main");
                /* Fail inside PMM itself (both 1-page pmm_alloc_frame and
                 * multi-page pmm_alloc_contiguous) for this child task only. */
                pmm_alloc_fail_runs_set(ct, 1u);
                pmm_alloc_fail_task_filter_set((uint32_t)cpid);
                pmm_alloc_fail_max_injections_set(1u);
                pmm_alloc_fail_countdown_set(1u);
            }
            event_set(&c_main.go_ev);
            status = task_waitpid((uint32_t)cpid);
            pmm_alloc_fail_runs_clear();
            pmm_alloc_fail_countdown_clear();
            pmm_alloc_fail_task_filter_clear();
            pmm_alloc_fail_max_injections_clear();
            TEST_ASSERT_EQ(sched_test_xsave_alloc_attempts() - att0, 1u,
                           "child main-thread #NM made exactly one XSAVE allocation attempt");
            TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - inj0, 1u,
                           "real PMM allocator failed exactly once without redundant #NM retry");
            if (ct) {
                TEST_ASSERT_EQ((uint64_t)ct->state, (uint64_t)TASK_DEAD,
                               "child task transitioned to TASK_DEAD");
                TEST_ASSERT_EQ((uint64_t)(uint32_t)ct->exit_status, (uint64_t)(uint32_t)(-1),
                               "child task recorded exit_status -1");
                TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&ct->cleaned_up, __ATOMIC_ACQUIRE), 1u,
                               "task_waitpid ran task_cleanup on failed child");
                TEST_ASSERT(ct->stack_base == (uint8_t *)0,
                            "child task kernel stack reclaimed");
                TEST_ASSERT(ct->threads[0].xsave_area == (void *)0 && ct->threads[0].fpu_used == 0u,
                            "child main thread has no leaked XSAVE state");
            }
            task_test_reclaim_tail_slot((uint32_t)cpid);
            TEST_ASSERT_EQ((uint64_t)task_count(), (uint64_t)tasks_before,
                           "tail task slot reclaimed back to baseline");
        }
        __atomic_store_n(&s_nm_main_ctx, (struct nm_fail_ctx *)0, __ATOMIC_RELEASE);
        TEST_ASSERT_EQ((uint64_t)(uint32_t)status, (uint64_t)(uint32_t)(-1),
                       "main-thread #NM OOM failed closed via task_exit(-1)");
        TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&c_main.reached_after, __ATOMIC_ACQUIRE), 0u,
                       "child main thread never resumed on stale FPU registers");
    }

    /* Case 4: isolated ring-3 task main thread exhausts both attempts on its
     * first user-mode SIMD instruction -> fails closed via task_exit(-1),
     * destroys its user PML4 + owned user pages, and reclaims its tail slot. */
    {
        uint32_t tasks_before = task_count();
        struct nm_fail_ctx c_r3;
        uint32_t r3_nalloc = 0u;
        int r3_released = 0;

        memset(&c_r3, 0, sizeof(c_r3));
        event_init(&c_r3.go_ev, "nm_r3_go", EVENT_MANUAL_RESET, 0);
        event_init(&c_r3.enter_ev, "nm_r3_ent", EVENT_MANUAL_RESET, 0);
        __atomic_store_n(&s_nm_main_ctx, &c_r3, __ATOMIC_RELEASE);

        cpid = task_create(test_nm_ring3_fail_task, "nm_oom_r3");
        TEST_ASSERT(cpid > 0, "created isolated ring-3 task for user #NM OOM");
        if (cpid > 0) {
            struct task *ct = task_get_by_pid((uint32_t)cpid);
            uint32_t map_yields;
            TEST_ASSERT(ct != (struct task *)0, "resolved ring-3 child task pointer");
            event_set(&c_r3.go_ev);
            for (map_yields = 0u; map_yields < 100000u; map_yields++) {
                if (__atomic_load_n(&c_r3.mapped_flag, __ATOMIC_ACQUIRE) != 0u)
                    break;
                if (ct && __atomic_load_n(&ct->state, __ATOMIC_ACQUIRE) == TASK_DEAD)
                    break;
                yield();
            }
            TEST_ASSERT(c_r3.r3_code_phys != 0u && c_r3.r3_stack_phys != 0u &&
                        c_r3.r3_root_phys != 0u,
                        "ring-3 child recorded its physical code, stack, and PML4 frames");
            if (c_r3.r3_code_phys && c_r3.r3_stack_phys && c_r3.r3_root_phys) {
                TEST_ASSERT_EQ((uint64_t)pmm_frame_is_free(c_r3.r3_code_phys), 0u,
                               "ring-3 code frame is owned in PMM before teardown");
                TEST_ASSERT_EQ((uint64_t)pmm_frame_is_free(c_r3.r3_stack_phys), 0u,
                               "ring-3 stack frame is owned in PMM before teardown");
                TEST_ASSERT_EQ((uint64_t)pmm_frame_is_free(c_r3.r3_root_phys), 0u,
                               "ring-3 PML4 frame is owned in PMM before teardown");
                /* Record the 3 designated frames under the PMM lock before teardown
                 * so concurrent reuse after free cannot cause false failures. */
                pmm_test_track_begin();
                pmm_test_track_feed(0, (uint64_t)(c_r3.r3_code_phys / 4096u));
                pmm_test_track_feed(0, (uint64_t)(c_r3.r3_stack_phys / 4096u));
                pmm_test_track_feed(0, (uint64_t)(c_r3.r3_root_phys / 4096u));
            }
            if (ct) {
                TEST_ASSERT_EQ((uint64_t)klog_watch_expect_thread(
                                   "sched", "nm_handler: XSAVE alloc failed",
                                   &ct->threads[0], __FILE__, __LINE__),
                               (uint64_t)KLOG_WATCH_OK,
                               "registered thread-scoped #NM LOG_ERROR expectation for ring-3 child");
                sched_test_fail_next_xsave_alloc(&ct->threads[0], 1u);
            }
            event_set(&c_r3.enter_ev);
            status = task_waitpid((uint32_t)cpid);
            if (c_r3.r3_code_phys && c_r3.r3_stack_phys && c_r3.r3_root_phys)
                r3_released = pmm_test_track_end(&r3_nalloc);
            TEST_ASSERT_EQ((uint64_t)sched_test_xsave_fail_remaining(), 0u,
                           "ring-3 main-thread #NM consumed OOM injection");
            sched_test_fail_next_xsave_alloc((struct thread *)0, 0u);
            TEST_ASSERT_EQ((uint64_t)sched_test_last_nm_cpl(), 3u,
                           "nm_handler received genuine CPL=3 ring-3 exception frame");
            if (ct) {
                TEST_ASSERT_EQ((uint64_t)ct->state, (uint64_t)TASK_DEAD,
                               "ring-3 child transitioned to TASK_DEAD");
                TEST_ASSERT_EQ((uint64_t)(uint32_t)ct->exit_status, (uint64_t)(uint32_t)(-1),
                               "ring-3 child failed closed with exit_status -1 (never ran SYS_EXIT(0))");
                TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&ct->cleaned_up, __ATOMIC_ACQUIRE), 1u,
                               "task_waitpid ran task_cleanup on ring-3 child");
                TEST_ASSERT_EQ((uint64_t)ct->cr3, 0u,
                               "ring-3 child user address space destroyed at cleanup");
                TEST_ASSERT(ct->threads[0].xsave_area == (void *)0 && ct->threads[0].fpu_used == 0u,
                            "ring-3 child has no leaked XSAVE state");
            }
            task_test_reclaim_tail_slot((uint32_t)cpid);
            TEST_ASSERT_EQ((uint64_t)task_count(), (uint64_t)tasks_before,
                           "ring-3 child tail task slot reclaimed");
        }
        __atomic_store_n(&s_nm_main_ctx, (struct nm_fail_ctx *)0, __ATOMIC_RELEASE);
        TEST_ASSERT_EQ((uint64_t)(uint32_t)status, (uint64_t)(uint32_t)(-1),
                       "ring-3 #NM OOM returned -1");
        TEST_ASSERT_EQ((uint64_t)r3_nalloc, 3u,
                       "tracked exactly the 3 designated ring-3 physical frames");
        TEST_ASSERT_EQ((uint64_t)r3_released, 1u,
                       "ring-3 code, stack, and PML4 frames were all released under PMM lock at cleanup");
    }
}

struct xsave_life_ctx {
    event_t  start_ev;
    event_t  release_ev;
    uint32_t wait_start;
    volatile uint32_t ready_flag;
    uint64_t area_addr;
    uint32_t pages;
    uint32_t fpu_used;
    uint32_t init_fcw;
    uint32_t init_mxcsr;
    uint32_t dirty_mxcsr;
    uint64_t live_pages_while_running;
    uint32_t pages_allocated_in_pmm;
};

static int test_xsave_wait_ready_or_dead(struct xsave_life_ctx *ctx,
                                         struct thread *thr)
{
    uint32_t yields;
    for (yields = 0u; yields < 100000u; yields++) {
        if (__atomic_load_n(&ctx->ready_flag, __ATOMIC_ACQUIRE) != 0u)
            return 1;
        if (thr && __atomic_load_n(&thr->state, __ATOMIC_ACQUIRE) == THREAD_DEAD)
            return 0;
        yield();
    }
    return __atomic_load_n(&ctx->ready_flag, __ATOMIC_ACQUIRE) != 0u;
}

static void test_xsave_life_worker(void *arg)
{
    struct xsave_life_ctx *ctx = (struct xsave_life_ctx *)arg;
    struct thread *self = thread_current();

    if (ctx->wait_start)
        event_wait(&ctx->start_ev);

    ctx->init_fcw   = (uint32_t)test_fpu_read_fcw();
    ctx->init_mxcsr = test_fpu_read_mxcsr();
    if (ctx->dirty_mxcsr)
        test_fpu_write_mxcsr(ctx->dirty_mxcsr);

    ctx->area_addr = (uint64_t)(uintptr_t)self->xsave_area;
    ctx->pages     = self->xsave_pages;
    ctx->fpu_used  = self->fpu_used;
    ctx->live_pages_while_running = sched_test_xsave_live_pages();
    ctx->pages_allocated_in_pmm = 0u;
    if (self->xsave_area && self->xsave_pages > 0u) {
        uintptr_t base_phys = mm_hhdm_to_phys(self->xsave_area);
        uint32_t p;
        for (p = 0; p < self->xsave_pages; p++) {
            if (!pmm_frame_is_free(base_phys + (uintptr_t)p * 4096u))
                ctx->pages_allocated_in_pmm++;
        }
    }
    __atomic_store_n(&ctx->ready_flag, 1u, __ATOMIC_RELEASE);
    event_wait(&ctx->release_ev);
    thread_exit(0);
}

static void test_sched_xsave_lifecycle_and_slot_reuse(void)
{
    extern struct cpu_features g_cpu;
    struct task *cur = task_current();
    struct xsave_life_ctx c1, c2, c3;
    uint32_t expected_size = g_cpu.xsave_size_max ? g_cpu.xsave_size_max : 512u;
    uint32_t expected_pages = (expected_size + 4095u) / 4096u;
    uint64_t live0, frees0;
    uint32_t nalloc1 = 0u, nalloc2 = 0u;
    int released1 = 0, released2 = 0;
    int ready1 = 0, ready2 = 0, ready3 = 0;
    int tid1, tid2, tid3;

    memset(&c1, 0, sizeof(c1));
    memset(&c2, 0, sizeof(c2));
    memset(&c3, 0, sizeof(c3));
    event_init(&c1.release_ev, "xs_rel1", EVENT_MANUAL_RESET, 0);
    event_init(&c2.release_ev, "xs_rel2", EVENT_MANUAL_RESET, 0);
    event_init(&c3.start_ev,   "xs_str3", EVENT_MANUAL_RESET, 0);
    event_init(&c3.release_ev, "xs_rel3", EVENT_MANUAL_RESET, 0);
    c1.dirty_mxcsr = 0x7F80u;
    c3.wait_start  = 1u;

    live0  = sched_test_xsave_live_pages();
    frees0 = sched_test_xsave_free_events();

    tid1 = kthread_create(test_xsave_life_worker, &c1, 0);
    TEST_ASSERT(tid1 > 0, "created lifecycle thread 1");
    if (tid1 > 0) {
        ready1 = test_xsave_wait_ready_or_dead(&c1, &cur->threads[tid1]);
        if (ready1 && c1.area_addr && c1.pages > 0u) {
            uintptr_t p1 = mm_hhdm_to_phys((const void *)(uintptr_t)c1.area_addr);
            uint32_t pi;
            pmm_test_track_begin();
            for (pi = 0; pi < c1.pages; pi++)
                pmm_test_track_feed(0, (uint64_t)(p1 / 4096u) + (uint64_t)pi);
        }
        event_set(&c1.release_ev);
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid1), 0u, "lifecycle thread 1 joined");
        if (ready1 && c1.area_addr && c1.pages > 0u)
            released1 = pmm_test_track_end(&nalloc1);
    }

    TEST_ASSERT_EQ((uint64_t)ready1, 1u, "lifecycle thread 1 reached ready barrier");
    TEST_ASSERT(c1.area_addr != 0u, "thread 1 allocated per-thread XSAVE area");
    TEST_ASSERT_EQ(c1.area_addr & 63u, 0u, "per-thread XSAVE area is 64-byte aligned");
    TEST_ASSERT_EQ((uint64_t)c1.pages, (uint64_t)expected_pages,
                   "per-thread XSAVE area matches expected page count");
    TEST_ASSERT_EQ((uint64_t)c1.pages_allocated_in_pmm, (uint64_t)expected_pages,
                   "all physical XSAVE frames of worker 1 were owned in PMM while running");
    TEST_ASSERT_EQ((uint64_t)nalloc1, (uint64_t)expected_pages,
                   "tracked exact XSAVE frame count for worker 1");
    TEST_ASSERT_EQ((uint64_t)released1, 1u,
                   "every physical XSAVE frame of worker 1 was released under PMM lock on join");
    TEST_ASSERT_EQ((uint64_t)c1.fpu_used, 1u, "thread 1 marked fpu_used after #NM");
    TEST_ASSERT_EQ(c1.live_pages_while_running, live0 + (uint64_t)expected_pages,
                   "worker 1 increased live XSAVE pages by exact expected count");
    TEST_ASSERT_EQ(sched_test_xsave_live_pages(), live0,
                   "joining worker 1 returned its exact XSAVE pages to PMM");
    TEST_ASSERT_EQ(sched_test_xsave_free_events(), frees0 + 1u,
                   "joining worker 1 executed pmm_free_run for its XSAVE area");
    if (tid1 > 0 && (uint32_t)tid1 < THREAD_MAX) {
        TEST_ASSERT(cur->threads[tid1].xsave_area == (void *)0,
                    "reaped thread slot cleared xsave_area");
        TEST_ASSERT_EQ((uint64_t)cur->threads[tid1].xsave_pages, 0u,
                       "reaped thread slot cleared xsave_pages");
        TEST_ASSERT_EQ((uint64_t)cur->threads[tid1].fpu_used, 0u,
                       "reaped thread slot cleared fpu_used");
    }

    /* Reuse the EXACT same thread slot and confirm zero state leaked and exact
     * PMM physical-frame release under lock for the second lifetime too. */
    tid2 = kthread_create(test_xsave_life_worker, &c2, 0);
    TEST_ASSERT_EQ((uint64_t)tid2, (uint64_t)tid1,
                   "lifecycle thread 2 reused the exact reaped thread slot");
    if (tid2 > 0) {
        ready2 = test_xsave_wait_ready_or_dead(&c2, &cur->threads[tid2]);
        if (ready2 && c2.area_addr && c2.pages > 0u) {
            uintptr_t p2 = mm_hhdm_to_phys((const void *)(uintptr_t)c2.area_addr);
            uint32_t pi;
            pmm_test_track_begin();
            for (pi = 0; pi < c2.pages; pi++)
                pmm_test_track_feed(0, (uint64_t)(p2 / 4096u) + (uint64_t)pi);
        }
        event_set(&c2.release_ev);
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid2), 0u, "lifecycle thread 2 joined");
        if (ready2 && c2.area_addr && c2.pages > 0u)
            released2 = pmm_test_track_end(&nalloc2);
    }
    TEST_ASSERT_EQ((uint64_t)ready2, 1u, "lifecycle thread 2 reached ready barrier");
    TEST_ASSERT_EQ((uint64_t)c2.pages_allocated_in_pmm, (uint64_t)expected_pages,
                   "all physical XSAVE frames of worker 2 were owned in PMM while running");
    TEST_ASSERT_EQ((uint64_t)nalloc2, (uint64_t)expected_pages,
                   "tracked exact XSAVE frame count for worker 2");
    TEST_ASSERT_EQ((uint64_t)released2, 1u,
                   "every physical XSAVE frame of worker 2 was released under PMM lock on join");
    TEST_ASSERT_EQ((uint64_t)c2.init_fcw, 0x037Fu, "reused slot starts with clean FCW 0x037F");
    TEST_ASSERT_EQ((uint64_t)c2.init_mxcsr, 0x1F80u, "reused slot starts with clean MXCSR 0x1F80");
    TEST_ASSERT_EQ(c2.live_pages_while_running, live0 + (uint64_t)expected_pages,
                   "worker 2 increased live XSAVE pages by exact expected count");
    TEST_ASSERT_EQ(sched_test_xsave_live_pages(), live0,
                   "joining worker 2 returned its exact XSAVE pages to PMM");
    TEST_ASSERT_EQ(sched_test_xsave_free_events(), frees0 + 2u,
                   "joining worker 2 executed pmm_free_run for its XSAVE area");

    /* Exercise early-death path: inject scoped XSAVE OOM before the worker
     * reaches its ready barrier and verify the parent observes THREAD_DEAD
     * without hanging and completes thread_join cleanup cleanly. */
    tid3 = kthread_create(test_xsave_life_worker, &c3, 0);
    TEST_ASSERT(tid3 > 0, "created early-death lifecycle thread 3");
    if (tid3 > 0) {
        int32_t st3;
        TEST_ASSERT_EQ((uint64_t)klog_watch_expect_thread(
                           "sched", "nm_handler: XSAVE alloc failed",
                           &cur->threads[tid3], __FILE__, __LINE__),
                       (uint64_t)KLOG_WATCH_OK,
                       "registered thread-scoped #NM LOG_ERROR expectation for early-death worker");
        sched_test_fail_next_xsave_alloc(&cur->threads[tid3], 1u);
        event_set(&c3.start_ev);
        ready3 = test_xsave_wait_ready_or_dead(&c3, &cur->threads[tid3]);
        event_set(&c3.release_ev);
        st3 = thread_join((uint32_t)tid3);
        TEST_ASSERT_EQ((uint64_t)sched_test_xsave_fail_remaining(), 0u,
                       "early-death worker consumed XSAVE OOM injection");
        sched_test_fail_next_xsave_alloc((struct thread *)0, 0u);
        TEST_ASSERT_EQ((uint64_t)ready3, 0u,
                       "parent observed early worker death before ready barrier without hanging");
        TEST_ASSERT_EQ((uint64_t)(uint32_t)st3, (uint64_t)(uint32_t)(-1),
                       "early-death worker exited with -1 on XSAVE OOM");
        if ((uint32_t)tid3 < THREAD_MAX) {
            TEST_ASSERT(cur->threads[tid3].xsave_area == (void *)0 &&
                        cur->threads[tid3].fpu_used == 0u,
                        "early-death worker slot cleaned up with no leaked XSAVE state");
        }
        TEST_ASSERT_EQ(sched_test_xsave_live_pages(), live0,
                       "early-death worker left live XSAVE page count unchanged");
    }
}

struct pkru_iso_ctx {
    uint32_t target_pkru;
    uint32_t initial_pkru;
    uint32_t after_yield_pkru;
    uint32_t after_nm_pkru;
    volatile uint32_t *turn;
    uint32_t my_turn;
};

static int test_local_cr4_pke_active(void)
{
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    return (cr4 & CR4_PKE) != 0u;
}

static void test_pkru_before_simd_worker(void *arg)
{
    struct pkru_iso_ctx *ctx = (struct pkru_iso_ctx *)arg;

    if (!test_local_cr4_pke_active()) {
        ctx->initial_pkru = thread_current()->pkru;
        ctx->after_yield_pkru = ctx->initial_pkru;
        ctx->after_nm_pkru = ctx->initial_pkru;
        thread_exit(0);
    }

    {
        uint32_t eax, edx;
        __asm__ volatile ("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0u));
        ctx->initial_pkru = eax;

        /* Write distinct PKRU BEFORE executing any SIMD instruction (fpu_used == 0). */
        __asm__ volatile ("wrpkru" : : "a"(ctx->target_pkru), "c"(0u), "d"(0u) : "memory");
        __atomic_store_n(ctx->turn, ctx->my_turn ^ 1u, __ATOMIC_RELEASE);
        yield();
        yield();

        __asm__ volatile ("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0u));
        ctx->after_yield_pkru = eax;

        /* Now trigger first #NM SIMD load: PKRU must survive XRSTOR64! */
        (void)test_fpu_read_mxcsr();
        __asm__ volatile ("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0u));
        ctx->after_nm_pkru = eax;
    }
    thread_exit(0);
}

static void test_sched_per_thread_pkru_before_simd(void)
{
    extern int pku_enabled;
    volatile uint32_t turn = 0;
    struct pkru_iso_ctx a, b;
    int saved_pku = __atomic_load_n(&pku_enabled, __ATOMIC_ACQUIRE);
    int local_pke = test_local_cr4_pke_active();
    int tid_a, tid_b;

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    /* Keep key 0 (bits 0..1) full access (00); vary keys 1..2 only. */
    a.target_pkru = 0x55555550u; a.turn = &turn; a.my_turn = 0;
    b.target_pkru = 0x55555544u; b.turn = &turn; b.my_turn = 1;

    /* Simulate AP capability skew (global pku_enabled=0 while local CR4.PKE=1):
     * BSP context switches must STILL preserve per-thread hardware PKRU. */
    if (local_pke)
        __atomic_store_n(&pku_enabled, 0, __ATOMIC_RELEASE);

    tid_a = kthread_create(test_pkru_before_simd_worker, &a, 0);
    tid_b = kthread_create(test_pkru_before_simd_worker, &b, 0);
    TEST_ASSERT(tid_a > 0 && tid_b > 0, "created two PKRU-before-SIMD sibling threads");
    if (tid_a > 0)
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_a), 0u, "PKRU sibling A joined");
    if (tid_b > 0)
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid_b), 0u, "PKRU sibling B joined");

    if (local_pke)
        __atomic_store_n(&pku_enabled, saved_pku, __ATOMIC_RELEASE);

    TEST_ASSERT_EQ((uint64_t)a.initial_pkru, (uint64_t)THREAD_PKRU_DEFAULT,
                   "sibling A started with default PKRU");
    TEST_ASSERT_EQ((uint64_t)b.initial_pkru, (uint64_t)THREAD_PKRU_DEFAULT,
                   "sibling B started with default PKRU");
    if (local_pke) {
        TEST_ASSERT_EQ((uint64_t)a.after_yield_pkru, (uint64_t)a.target_pkru,
                       "sibling A preserved pre-SIMD PKRU across yield (even under skew)");
        TEST_ASSERT_EQ((uint64_t)b.after_yield_pkru, (uint64_t)b.target_pkru,
                       "sibling B preserved pre-SIMD PKRU across yield (even under skew)");
        TEST_ASSERT_EQ((uint64_t)a.after_nm_pkru, (uint64_t)a.target_pkru,
                       "sibling A preserved PKRU across first #NM XRSTOR64");
        TEST_ASSERT_EQ((uint64_t)b.after_nm_pkru, (uint64_t)b.target_pkru,
                       "sibling B preserved PKRU across first #NM XRSTOR64");
    }
}

struct fork_fpu_ctx {
    int      child_pid;
    uint64_t caller_area;
    uint64_t child_area;
    uint32_t child_fpu_used;
};

static uint8_t s_fork_fpu_dummy_stack[4096] __attribute__((aligned(16)));
static volatile uint32_t s_fork_child_ran = 0;
static volatile uint32_t s_fork_child_mxcsr = 0;
static uint8_t s_fork_child_xmm0[16] __attribute__((aligned(16)));

static void test_fork_fpu_child_entry(void)
{
    uint8_t got[256] __attribute__((aligned(32)));
    uint32_t i;

    test_fpu_store_xmm16(got);
    for (i = 0; i < 16u; i++)
        s_fork_child_xmm0[i] = got[i];
    __atomic_store_n(&s_fork_child_mxcsr, test_fpu_read_mxcsr(), __ATOMIC_RELEASE);
    __atomic_store_n(&s_fork_child_ran, 1u, __ATOMIC_RELEASE);
    task_exit(0);
}

static void test_fork_fpu_secondary_worker(void *arg)
{
    struct fork_fpu_ctx *ctx = (struct fork_fpu_ctx *)arg;
    struct interrupt_frame frame;
    uint8_t want[256] __attribute__((aligned(32)));
    uint32_t i;
    int pid;

    memset(&frame, 0, sizeof(frame));
    frame.rip    = (uint64_t)(uintptr_t)test_fork_fpu_child_entry;
    frame.cs     = 0x08u; /* GDT_KERNEL_CODE */
    frame.rflags = 0x202u;
    frame.rsp    = (uint64_t)(uintptr_t)(s_fork_fpu_dummy_stack + sizeof(s_fork_fpu_dummy_stack));
    frame.ss     = 0x10u; /* GDT_KERNEL_DATA */

    for (i = 0; i < 256u; i++)
        want[i] = (uint8_t)(0x77u ^ (i * 5u));

    /* Establish live hardware FPU state on THIS secondary thread (distinct from
     * thread 0's 0x3F80 / 0xAA pattern) without yielding before fork. */
    test_fpu_write_mxcsr(0x5F80u);
    test_fpu_load_xmm16(want);
    ctx->caller_area = (uint64_t)(uintptr_t)thread_current()->xsave_area;

    pid = task_fork(&frame);
    ctx->child_pid = pid;
    if (pid > 0 && (uint32_t)pid < TASK_MAX) {
        struct task *ct = task_get_by_pid((uint32_t)pid);
        if (ct) {
            ctx->child_area     = (uint64_t)(uintptr_t)ct->threads[0].xsave_area;
            ctx->child_fpu_used = ct->threads[0].fpu_used;
        }
        (void)task_waitpid((uint32_t)pid);
        task_test_reclaim_tail_slot((uint32_t)pid);
    }

    thread_exit(0);
}

static void test_sched_secondary_thread_fork_fpu_snapshot(void)
{
    struct fork_fpu_ctx ctx;
    struct interrupt_frame oom_frame;
    uint8_t parent_want[256] __attribute__((aligned(32)));
    uint32_t saved_mxcsr = test_fpu_read_mxcsr();
    uintptr_t root = vmm_create_user_pml4();
    uint32_t i, diff = 0;
    int oom_rc = 0, tid;

    TEST_ASSERT(root != 0u, "allocated temporary private user root for fork FPU test");
    if (!root)
        return;

    /* Install a valid private root (mirroring test_vmm.c:1049) so
     * fork_address_space() succeeds and task_fork_held() reaches XSAVE. */
    task_exec_test_replace_root(root);

    memset(&ctx, 0, sizeof(ctx));
    memset(&oom_frame, 0, sizeof(oom_frame));
    memset(s_fork_child_xmm0, 0, sizeof(s_fork_child_xmm0));
    __atomic_store_n(&s_fork_child_ran, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_fork_child_mxcsr, 0u, __ATOMIC_RELEASE);

    /* Give thread 0 a distinct live FPU pattern so copying thread 0 by mistake
     * is immediately caught, AND exercise fork XSAVE OOM unwind on the runner
     * thread (which owns the klog_watch expectation). */
    for (i = 0; i < 256u; i++)
        parent_want[i] = (uint8_t)(0xAAu ^ i);
    test_fpu_write_mxcsr(0x3F80u);
    test_fpu_load_xmm16(parent_want);

    sched_test_fail_next_xsave_alloc(thread_current(), 1u);
    TEST_KLOG_EXPECT("sched", "task_fork: cannot allocate XSAVE area");
    oom_rc = task_fork(&oom_frame);
    TEST_ASSERT_EQ((uint64_t)sched_test_xsave_fail_remaining(), 0u,
                   "task_fork OOM test actually reached and consumed child XSAVE injection");
    sched_test_fail_next_xsave_alloc((struct thread *)0, 0u);
    TEST_ASSERT_EQ((uint64_t)(uint32_t)oom_rc, (uint64_t)(uint32_t)(-1),
                   "task_fork failed cleanly when child XSAVE alloc failed");

    /* Now fork from a secondary thread with its own live FPU state. */
    tid = kthread_create(test_fork_fpu_secondary_worker, &ctx, 0);
    TEST_ASSERT(tid > 0, "created secondary-thread fork FPU worker");
    if (tid > 0)
        TEST_ASSERT_EQ((uint64_t)thread_join((uint32_t)tid), 0u, "secondary fork worker joined");

    task_exec_test_replace_root(0);
    test_fpu_write_mxcsr(saved_mxcsr);

    TEST_ASSERT(ctx.child_pid > 0, "secondary thread fork succeeded");
    TEST_ASSERT(ctx.child_area != 0u && ctx.child_area != ctx.caller_area,
                "fork child owns an independent XSAVE buffer");
    TEST_ASSERT_EQ((uint64_t)ctx.child_fpu_used, 1u,
                   "fork child marked fpu_used after snapshotting caller");
    TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&s_fork_child_ran, __ATOMIC_ACQUIRE), 1u,
                   "fork child ran and sampled inherited FPU state");
    TEST_ASSERT_EQ((uint64_t)__atomic_load_n(&s_fork_child_mxcsr, __ATOMIC_ACQUIRE), 0x5F80u,
                   "fork child inherited secondary caller's live MXCSR (not thread 0's)");
    for (i = 0; i < 16u; i++) {
        if (s_fork_child_xmm0[i] != (uint8_t)(0x77u ^ (i * 5u)))
            diff++;
    }
    TEST_ASSERT_EQ((uint64_t)diff, 0u,
                   "fork child inherited secondary caller's live XMM0 (not thread 0's)");
}

void test_register_sched(void)
{
    test_suite_register_cat("Sched: workqueue caller-owned items",
                            test_workqueue_enqueue_owned_item, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: accounting FILETIME conversion",
                            test_acct_filetime_conversion, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: accounting tick quantum",
                            test_acct_tick_quantum, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: accounting ring classification",
                            test_acct_ring_classification, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: accounting CreateTime validity",
                            test_acct_current_task_create_time, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC init fields",
                            test_dpc_init_fields, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: threaded DPC worker started",
                            test_dpc_worker_started, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeInitializeThreadedDpc sets threaded",
                            test_dpc_init_threaded, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC drain executes at DISPATCH_LEVEL",
                            test_dpc_drain_executes, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeFlushQueuedDpcs runs callback at DISPATCH",
                            test_dpc_flush_runs_at_dispatch, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC insert/remove + queued_cpu",
                            test_dpc_insert_remove, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC drain depth accounting",
                            test_dpc_drain_depth_accounting, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC threaded handoff depth accounting",
                            test_dpc_threaded_handoff_depth, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: dpc_sample_queue argument contract",
                            test_dpc_sample_queue_contract, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC HighImportance head-insert",
                            test_dpc_high_importance_head, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC importance ABI values",
                            test_dpc_importance_abi_values, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer init fields",
                            test_ktimer_init_fields, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer set/cancel + owner CPU",
                            test_ktimer_set_cancel, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer single-shot fires + queues DPC",
                            test_ktimer_single_shot_fires, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer periodic re-arm",
                            test_ktimer_periodic_rearm, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer NULL-dpc fires",
                            test_ktimer_null_dpc_fires, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer future timer does not fire",
                            test_ktimer_future_no_fire, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer re-arm replaces DPC",
                            test_ktimer_rearm_replaces_dpc, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer overdue periodic bounded re-arm",
                            test_ktimer_overdue_periodic_bounded, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: ktimer DPC target normalized to service CPU",
                            test_ktimer_dpc_target_normalized, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KINTERRUPT init fields",
                            test_kinterrupt_init_fields, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeSynchronizeExecution runs at SynchronizeIrql",
                            test_kinterrupt_synchronize_runs, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeSynchronizeExecution self-ISR rejected",
                            test_kinterrupt_self_isr_rejected, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeRequestDpcFromIsr enqueues",
                            test_kerequestdpc_enqueues, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KINTERRUPT bind CAS (exclusive, idempotent)",
                            test_kinterrupt_bind_exclusive, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KAPC init fields",
                            test_apc_init_fields, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeInsertQueueApc / KeRemoveQueueApc",
                            test_apc_insert_remove, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeInsertQueueApc to DEAD thread rejected",
                            test_apc_insert_to_dead_rejected, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: critical/guarded region APC gating",
                            test_apc_regions, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KiDeliverApc normal kernel APC",
                            test_apc_deliver_kernel_normal, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: special APC delivered via KeLowerIrql in critical region",
                            test_apc_deliver_special_via_lower_in_critical, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KiDeliverApc special kernel APC",
                            test_apc_deliver_special_kernel, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: critical region suppresses APC delivery",
                            test_apc_deliver_critical_suppressed, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: guarded region suppresses special APC",
                            test_apc_deliver_guarded_suppresses_special, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeLeaveCriticalRegion delivers deferred APC",
                            test_apc_leave_critical_delivers, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeLeaveGuardedRegion delivers deferred special APC",
                            test_apc_leave_guarded_delivers_special, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: apc_rundown_thread runs RundownRoutine",
                            test_apc_rundown_runs, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: IRQL_REQUIRE_AT_MOST violation counter",
                            test_irql_require_at_most, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: IRQL_REQUIRE_AT_LEAST violation counter",
                            test_irql_require_at_least, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeLowerIrqlForced forced-lower counter",
                            test_irql_forced_lower, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: irql_store is the visible level",
                            test_irql_store_is_the_visible_level, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeLowerIrqlForced rejects a raise",
                            test_irql_forced_lower_rejects_raise, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeRaise/KeLowerIrql monotonic mismatch counted",
                            test_irql_monotonic_violation_counted, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: kernel_apc_depth tracks insert/remove/rundown",
                            test_apc_kernel_depth, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC watchdog limit follows the clock",
                            test_dpc_watchdog_limit_follows_clock, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: DPC watchdog strict-mode toggle",
                            test_dpc_watchdog_strict_toggle, TEST_CAT_SCHED);
    test_suite_register_cat("dpc remote target: AP leaves the BSP thread's APC",
                            test_dpc_on_ap_leaves_bsp_apc_alone, TEST_CAT_SCHED);
    test_suite_register_cat("dpc remote target: runs on an idle AP",
                            test_dpc_remote_target_runs_on_idle_ap, TEST_CAT_SCHED);
    test_suite_register_cat("dpc watchdog: budget word transitions",
                            test_dpc_watchdog_budget_word, TEST_CAT_SCHED);
    test_suite_register_cat("dpc watchdog: BSP tick services other CPU slots",
                            test_dpc_watchdog_services_other_slots, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeRemoveQueueDpc cancels a threaded DPC",
                            test_dpc_threaded_remove, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: KeFlushQueuedDpcs waits for threaded DPC",
                            test_dpc_flush_threaded, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: irql_to_tpr band mapping",
                            test_irql_to_tpr_mapping, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: irql TPR-skip invariant",
                            test_irql_tpr_skip_invariant, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: event recheck under the lock stops a lost wakeup",
                            test_event_prepare_block_recheck, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: event full queue never blocks",
                            test_event_prepare_block_full_queue, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: auto-reset event skips stale waiters",
                            test_event_auto_set_skips_stale, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: event consumer waits for the setter's unlock",
                            test_event_consume_waits_for_setter, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: idle DPC worker blocks",
                            test_dpc_worker_blocks_when_idle, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: vector_to_irql boundaries",
                            test_vector_to_irql_boundaries, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: create thread",
                            test_sched_create_thread, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec_pending state",
                            test_exec_pending_state, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec frame handoff pass-through",
                            test_exec_take_pending_frame_passthrough,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec parked stack clear on fresh task",
                            test_exec_stack_pending_free_clear, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec stack pointers never alias",
                            test_exec_stack_pointers_never_alias,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec kernel-stack reclaim is leak-free",
                            test_exec_kernel_stack_reclaim_leak_free,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: task_create stacks are guarded and high",
                            test_task_create_high_stack, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec staging release is idempotent",
                            test_exec_staging_release_is_idempotent,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec staging empty/NULL token is safe",
                            test_exec_staging_release_empty_is_safe,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: exec staging kmalloc release shape",
                            test_exec_staging_kfree_shape, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: per-thread kernel_rsp mirror",
                            test_per_thread_kernel_rsp_mirror, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: cooperative-yield fairness (regression)",
                            test_sched_cooperative_yield_fairness,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: joined kthread slot reuse (regression)",
                            test_sched_kthread_slot_reuse, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: one thread maker", test_sched_one_thread_maker, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: thread created suspended", test_sched_created_suspended, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: race-barrier release(a_first=1) wins 100x",
                            test_sched_race_barrier_a_first, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: race-barrier release(a_first=0) wins 100x",
                            test_sched_race_barrier_b_first, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: race-barrier init clears state",
                            test_sched_race_barrier_init_clears_state,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: 40-level rq priority order + bsf + FIFO",
                            test_sched_rq_priority_order_and_fifo,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: rq O(1) remove, idempotency, and guards",
                            test_sched_rq_remove_and_guards,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: priority range validation and NT mapping",
                            test_sched_prio_validation_and_mapping,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: PI exact sched prio and NT lifecycle rq invariants",
                            test_sched_pi_and_lifecycle_invariants,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: cyclic mutex PI donation does not reenter guard",
                            test_sched_mutex_cyclic_pi_no_reentry,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: timed NtWaitForSingleObject does not starve lower-prio signaler",
                            test_sched_timed_single_wait_does_not_starve_signaler,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: process retirement with queued siblings and AP wakeup",
                            test_sched_process_retirement_and_ap_wakeup,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: 8-mutex transitive PI chain boundary",
                            test_sched_eight_mutex_pi_chain_boundary,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: timed event pre-deadline vs post-deadline serialization",
                            test_sched_timed_event_outcome_serialization,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: finite mutex and semaphore sub-tick waits",
                            test_sched_finite_mutex_sem_subtick_wait,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: multi-object WaitAny/WaitAll subscriber wake",
                            test_sched_multi_wait_subscriber_and_deadline,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: semaphore FIFO overflow timestamps and WaitAll restore",
                            test_sched_sem_fifo_overflow_and_waitall_restore,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: 32-bit PI donation counter (>255) and WaitAll PI",
                            test_sched_pi_32bit_counter_and_waitall_chain,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: canonical PROCESS_OBJECT and type-checked process handle",
                            test_sched_process_handle_resolution_and_canonical_obj,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: failed named mutant creation rollback and retry",
                            test_sched_named_mutant_handle_exhaustion_rollback,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: 513-mutex intact cycle PI withdrawal deboost",
                            test_sched_unbounded_cyclic_pi_deboost,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: per-thread SIMD/XMM/YMM/MXCSR/x87 isolation (yield)",
                            test_sched_per_thread_simd_isolation_yield,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: per-thread SIMD/XMM/YMM/MXCSR isolation (timer preempt)",
                            test_sched_per_thread_simd_isolation_preempt,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: #NM XSAVE allocation failure fails closed",
                            test_sched_xsave_alloc_failure_fail_closed,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: per-thread XSAVE lifecycle and slot reuse",
                            test_sched_xsave_lifecycle_and_slot_reuse,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: per-thread PKRU preserved before and across first #NM",
                            test_sched_per_thread_pkru_before_simd,
                            TEST_CAT_SCHED);
    test_suite_register_cat("Sched: a tick at DISPATCH_LEVEL switches no thread",
                            test_sched_tick_at_dispatch_keeps_thread, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: threads that yield keep their own IRQL",
                            test_sched_yield_keeps_own_level, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: a tick switch keeps a thread at APC_LEVEL",
                            test_sched_tick_keeps_apc_level, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: a yield at DISPATCH_LEVEL is reported",
                            test_sched_yield_at_dispatch_reported, TEST_CAT_SCHED);
    test_suite_register_cat("IRQL: a level change in an interrupt leaves the hardware alone",
                            test_irql_in_interrupt_leaves_hardware, TEST_CAT_SCHED);
    test_suite_register_cat("Sched: secondary-thread fork snapshots live caller FPU state",
                            test_sched_secondary_thread_fork_fpu_snapshot,
                            TEST_CAT_SCHED);
}

#endif /* KERNEL_TESTS */
