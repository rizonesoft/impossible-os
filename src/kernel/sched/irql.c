/* ============================================================================
 * irql.c -- Per-CPU IRQL tracking and transition primitives
 *
 * Implements the Windows NT-style IRQL model: each CPU tracks its current
 * interrupt request level.  KeRaiseIrql/KeLowerIrql enforce monotonic
 * transitions and program the LAPIC Task Priority Register (TPR) to mask
 * hardware interrupts below the active IRQL.
 *
 * IRQL-to-TPR mapping:
 *   PASSIVE/APC (0-1): TPR = 0x00  -- accept all hardware interrupts
 *   DISPATCH    (2):   TPR = 0x20  -- block ISA legacy vectors (group 0-1)
 *   DIRQL N   (3-14):  TPR = (N-1) << 4  -- block vectors below group N
 *   CLOCK+     (28+):  TPR = 0xFF  -- block all hardware interrupts
 *   HIGH       (31):   TPR = 0xFF  -- block all hardware interrupts
 * ============================================================================ */

#include "kernel/sched/irql.h"
#include "kernel/smp.h"
#include "kernel/sched/irql_store.h"
#include "kernel/drivers/lapic.h"
#include "kernel/klog.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/apc.h"
#include "kernel/sched/task.h"
#include "kernel/bugcheck.h"
#include "kernel/rtl/unwind.h"   /* RtlCaptureStackBackTrace: violation call chain */

/* ---- IRQL contract enforcement mode -------------------------------------- *
 *
 * Default = telemetry: violations are logged + counted, and the (mis)behaving
 * caller continues. Strict mode (NT "checked build" semantics) escalates every
 * violation to KeBugCheckEx(IRQL_NOT_LESS_OR_EQUAL) -- an explicit fault path,
 * so e.g. a blocking wait at DISPATCH_LEVEL traps immediately instead of
 * proceeding into a deadlock. Set-once at config time; a plain int read on the
 * violation path is race-safe. */
static int s_irql_strict;

void irql_set_strict(int on)        { s_irql_strict = on ? 1 : 0; }
int  irql_strict_enabled(void)      { return s_irql_strict; }

/* Record a violation: atomically bump the per-CPU counter, then -- in strict
 * mode -- trap IMMEDIATELY via KeBugCheckEx, before the caller's klog or any
 * other side effect runs (klog can do disk/VFS/PMM work in live-log mode, which
 * must not execute on the fatal path). MUST be called by each violation site
 * BEFORE its diagnostic klog. The atomic increment is reentry-safe vs a
 * same-CPU ISR/NMI that also records a violation. cur/limit -> bugcheck p1/p2. */
static void irql_record_violation(struct per_cpu_data *pcpu, uint64_t cur,
                                  uint64_t limit)
{
    __atomic_fetch_add(&pcpu->irql_violations, 1u, __ATOMIC_RELAXED);
    if (s_irql_strict)
        /* Param order matches the established BUGCHECK_IRQL_NOT_LESS_OR_EQUAL
         * convention (ex_lookaside.c): p1 = faulting context (none for a pure
         * IRQL contract check -> 0), p2 = current IRQL, p3 = required/limit IRQL,
         * p4 = CPU id, so crash dumps decode consistently. */
        KeBugCheckEx(BUGCHECK_IRQL_NOT_LESS_OR_EQUAL, 0, cur, limit,
                     (uint64_t)pcpu->cpu_id);
}

/* ---- LAPIC TPR programming ----------------------------------------------- */

/* Convert an IRQL to the LAPIC Task Priority Register value.
 *
 * The LAPIC TPR[7:4] (task priority class) masks all interrupt vectors
 * whose priority group (vector >> 4) is <= the TPR class.  This lets us
 * selectively block lower-priority device interrupts while allowing
 * higher-priority ones through. */
uint32_t irql_to_tpr(KIRQL irql)
{
    /* Software levels: accept all hardware interrupts */
    if (irql <= APC_LEVEL)
        return 0x00;

    /* DISPATCH_LEVEL: block ISA legacy range (priority groups 0-1) */
    if (irql == DISPATCH_LEVEL)
        return 0x20;

    /* Device IRQLs: block all vectors below this priority group.
     * TPR class = irql - 1, so vectors in group (irql-1) and below are masked,
     * and vectors in group irql and above can still deliver. */
    if (irql >= DIRQL_MIN && irql <= DIRQL_MAX)
        return (uint32_t)(irql - 1) << 4;

    /* System levels (CLOCK, IPI, POWER, HIGH): mask everything */
    return 0xFF;
}

/* Write a precomputed TPR value.  Safe no-op if LAPIC is not available
 * (single-CPU legacy fallback uses cli/sti only).  Transition callers pass
 * the already-mapped TPR value so the hot path computes irql_to_tpr() once
 * per IRQL rather than recomputing the target inside the writer. */
static void irql_write_tpr_value(uint32_t tpr)
{
    if (lapic_available())
        lapic_write(LAPIC_REG_TPR, tpr);
}

/* Whether a level change may touch the hardware (the TPR and the interrupt
 * flag). Inside an interrupt it may not: interrupts stay off until the interrupt
 * returns, so the TPR would mask nothing, and nothing on the way out would put
 * it back. A DPC drained by the tick that raised and lowered its level used to
 * leave the TPR at the DISPATCH class, which masks the timer for good, and to
 * turn interrupts on inside the interrupt. */
static inline int irql_owns_hardware(const struct per_cpu_data *pcpu)
{
    return pcpu->isr_depth == 0;
}

/* The yield gate is switching away from a thread at `outgoing`: the TPR that
 * thread raised is not the next thread's. It comes down to the PASSIVE class, so
 * the next thread keeps its timer. A software gate has no in-service interrupt,
 * so this is not the TPR write the interrupt path forbids. A thread resumed at
 * DISPATCH_LEVEL runs with nothing masked, which is safe: the tick does not
 * switch it, and its own lower writes the same value again. */
void irql_switch_release_tpr(KIRQL outgoing)
{
    if (irql_to_tpr(outgoing) != irql_to_tpr(PASSIVE_LEVEL))
        irql_write_tpr_value(irql_to_tpr(PASSIVE_LEVEL));
}

/* ---- Per-CPU IRQL access ------------------------------------------------- */

KIRQL KeGetCurrentIrql(void)
{
    /* One CPU's pointer and its level: a thread may move between the two. */
    uint64_t flags = local_irq_save();
    KIRQL irql = smp_this_cpu()->current_irql;

    local_irq_restore(flags);
    return irql;
}

/* ---- KeRaiseIrql --------------------------------------------------------- */

void KeRaiseIrql(KIRQL new_irql, KIRQL *old_irql)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL prev = pcpu->current_irql;

    /* Monotonic raise validation: a "raise" that lowers is a contract violation
     * -- count it (+ trap in strict mode), then clamp rather than corrupt state. */
    if (new_irql < prev) {
        irql_record_violation(pcpu, (uint64_t)prev, (uint64_t)new_irql);
        klog(LOG_ERROR, "irql",
             "KeRaiseIrql violation: CPU %u attempted lower %u -> %u",
             (uint64_t)pcpu->cpu_id, (uint64_t)prev, (uint64_t)new_irql);
        new_irql = prev;
    }

    /* Store previous for caller's restore */
    *old_irql = prev;

    /* Map both levels to their TPR class once (cheap branch cascade), so the
     * write path below does not recompute the target. */
    uint32_t new_tpr = irql_to_tpr(new_irql);
    uint32_t prev_tpr = irql_to_tpr(prev);

    /* Update per-CPU state */
    irql_store(pcpu, new_irql);

    /* For HIGH_LEVEL, also disable interrupts via CLI as the ultimate barrier
     * (TPR alone cannot mask NMI/SMI). The CLI is independent of the TPR-skip
     * below, and of irql_owns_hardware(): HIGH_LEVEL means interrupts are off.
     * Inside an interrupt they already are, so it changes nothing there. */
    if (new_irql >= HIGH_LEVEL) {
        __asm__ volatile("cli" ::: "memory");
    }

    /* Program the LAPIC TPR only when the priority class actually changes
     * (e.g. PASSIVE<->APC both map to 0x00, CLOCK/IPI/POWER/HIGH all map to
     * 0xFF, nested same-level raises map equal). The hardware TPR never masks
     * more than irql_to_tpr(current_irql) outside an interrupt: its writers are
     * this transition path, the yield gate's release and the two
     * PASSIVE-equivalent (TPR=0) LAPIC init writes, so a same-value store would
     * be a pure UC-MMIO tax on the spinlock hot path. */
    if (new_tpr != prev_tpr && irql_owns_hardware(pcpu))
        irql_write_tpr_value(new_tpr);
}

/* ---- KeLowerIrql --------------------------------------------------------- */

void KeLowerIrql(KIRQL old_irql)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL cur = pcpu->current_irql;

    /* Symmetric lower validation: a "lower" that raises is a contract violation
     * (typically a bad saved-IRQL restore) -- count it (+ trap in strict mode),
     * then clamp so we never accidentally raise. */
    if (old_irql > cur) {
        irql_record_violation(pcpu, (uint64_t)cur, (uint64_t)old_irql);
        klog(LOG_ERROR, "irql",
             "KeLowerIrql violation: CPU %u attempted raise %u -> %u",
             (uint64_t)pcpu->cpu_id, (uint64_t)cur, (uint64_t)old_irql);
        old_irql = cur;
    }

    /* DPC drain-on-lower (NT software-interrupt dispatch): crossing from
     * >= DISPATCH_LEVEL to below it, drain pending DPCs while the CPU runs at
     * DISPATCH_LEVEL with the CORRECT hardware priority -- program the LAPIC TPR
     * to the DISPATCH class and (if we were cli'd at HIGH) enable interrupts, so
     * DPC callbacks run at DISPATCH with device IRQs at/below DISPATCH masked
     * but higher ones serviced (the DPC contract). The per-CPU dpc_draining
     * guard, held ONLY across dpc_drain_current_cpu() (never across the APC
     * delivery that follows), stops a DPC that itself lowers IRQL from
     * re-entering the drain. dpc_drain_current_cpu() does no IRQL management and
     * early-outs on an empty queue. Spinlock release lowers current_irql
     * directly (not via KeLowerIrql), so this is NOT on the spinlock hot path.
     * Gate the whole bracket on dpc_current_cpu_has_pending() (one queue-head
     * read): the common empty path -- e.g. every INT 0x80 syscall-entry lower,
     * which enters here with cur at a software IDT level but no DPC queued --
     * then pays NO extra LAPIC TPR writes, only the single TPR store the lower
     * itself needs. */
    if (cur >= DISPATCH_LEVEL && old_irql < DISPATCH_LEVEL && !pcpu->dpc_draining &&
        dpc_current_cpu_has_pending()) {
        uint32_t disp_tpr = irql_to_tpr(DISPATCH_LEVEL);
        pcpu->dpc_draining = 1;
        irql_store(pcpu, DISPATCH_LEVEL);
        if (irql_to_tpr(cur) != disp_tpr && irql_owns_hardware(pcpu))
            irql_write_tpr_value(disp_tpr);
        if (cur >= HIGH_LEVEL && irql_owns_hardware(pcpu))
            __asm__ volatile("sti" ::: "memory");
        dpc_drain_current_cpu();
        pcpu->dpc_draining = 0;
        /* current_irql is now DISPATCH_LEVEL; lower the rest below. */
    }

    /* Lower from the current level to old_irql and deliver pending kernel APCs
     * (no DPC drain -- the guarded block above already handled that). */
    irql_lower_deliver(old_irql);
}

/* Lower current_irql to old_irql with TPR + interrupt-flag handling and kernel
 * APC delivery-on-lower, but NO DPC drain. Shared by KeLowerIrql (after its
 * guarded drain phase) and KiDispatchDpc (which must NOT trigger a second
 * batch nor hold a drain guard across the yieldable APC NormalRoutine). */
void irql_lower_deliver(KIRQL old_irql)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL cur;
    uint32_t old_tpr, cur_tpr;

    if (!pcpu)
        return;
    cur = pcpu->current_irql;
    if (old_irql > cur) {           /* never accidentally raise */
        /* Count + (strict) trap a bad direct restore through this public helper
         * (e.g. via KiDispatchDpc). KeLowerIrql already clamps + records before
         * calling here, so its own violation path is not double-counted. */
        irql_record_violation(pcpu, (uint64_t)cur, (uint64_t)old_irql);
        old_irql = cur;
    }

    old_tpr = irql_to_tpr(old_irql);
    cur_tpr = irql_to_tpr(cur);
    irql_store(pcpu, old_irql);

    /* Reprogram the LAPIC TPR only when the priority class actually changes
     * (e.g. APC->PASSIVE both TPR 0x00). See KeRaiseIrql for the invariant
     * that makes the skip safe. */
    if (old_tpr != cur_tpr && irql_owns_hardware(pcpu))
        irql_write_tpr_value(old_tpr);

    /* If we were at HIGH_LEVEL (cli), re-enable interrupts now that we have
     * lowered below it. Independent of the TPR-skip above. */
    if (cur >= HIGH_LEVEL && old_irql < HIGH_LEVEL && irql_owns_hardware(pcpu))
        __asm__ volatile("sti" ::: "memory");

    /* Kernel APC delivery-on-lower: crossing from >= APC_LEVEL to below it,
     * deliver pending kernel APCs to the current thread. Gate ONLY on a guarded
     * region (KeAreAllApcsDisabled blocks ALL kernel APC classes); a critical
     * region blocks only NORMAL APCs, so a special kernel APC must still be
     * delivered -- KiDeliverApc applies the precise per-APC region check itself.
     * No per-CPU reentrancy guard: a NormalRoutine may yield/block/exit, so a
     * CPU-scoped guard could leak across a context switch and wedge delivery;
     * the per-thread kernel_apc_in_progress flag bounds normal-APC reentrancy
     * and special APCs are self-limiting (each is dequeued once).
     *
     * BSP only: threads run only there, and thread_current() reads a global
     * cursor, so on a parked AP finishing a DPC it names the BSP's thread. Taking
     * that thread's APC here would run it concurrently with its owner. */
    if (cur >= APC_LEVEL && old_irql < APC_LEVEL && pcpu->cpu_id == 0) {
        struct thread *th = thread_current();
        if (th && th->apc_state.kernel_apc_pending && !KeAreAllApcsDisabled())
            KiDeliverApc((uint8_t)ApcKernelMode, (void *)0, (void *)0);
    }
}

/* ---- Timer interrupt: CLOCK_LEVEL to DISPATCH_LEVEL ----------------------- */

int irql_tick_lower_to_dispatch(void)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL target = pcpu->clock_interrupted_irql;

    if (target < DISPATCH_LEVEL)
        target = DISPATCH_LEVEL;
    if (target < pcpu->current_irql)
        irql_store(pcpu, target);

    return pcpu->current_irql == DISPATCH_LEVEL;
}

/* ---- Debug assertion: IRQL contract check -------------------------------- */

/* Return addresses above the violated check, so a violation names its call path
 * rather than only the function that holds the check (a CI-only violation in
 * event_wait on 2026-12-14 could not say which waiter was at DISPATCH). Frame 0
 * is the function holding the IRQL_REQUIRE_* check. Taken only at or below
 * DISPATCH_LEVEL, the walker's contract; above it the chain stays zero. Always
 * inlined into its two callers, so skipping one frame skips the _irql_check_*
 * frame itself. */
#define IRQL_VIOLATION_CHAIN 3u

static inline __attribute__((always_inline))
void irql_violation_chain(KIRQL cur, void **out)
{
    if (cur <= DISPATCH_LEVEL)
        (void)RtlCaptureStackBackTrace(1u, IRQL_VIOLATION_CHAIN, out, (uint32_t *)0);
}

void _irql_check_max(KIRQL max_irql, const char *caller)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL cur = pcpu->current_irql;

    if (cur > max_irql) {
        void *chain[IRQL_VIOLATION_CHAIN] = { 0 };
        irql_record_violation(pcpu, (uint64_t)cur, (uint64_t)max_irql);
        irql_violation_chain(cur, chain);
        klog(LOG_ERROR, "irql",
             "IRQL violation in %s: CPU %u at IRQL %u, max allowed %u, from %p <- %p <- %p",
             caller ? caller : "?",
             (uint64_t)pcpu->cpu_id, (uint64_t)cur, (uint64_t)max_irql,
             (uint64_t)(uintptr_t)chain[0], (uint64_t)(uintptr_t)chain[1],
             (uint64_t)(uintptr_t)chain[2]);
    }
}

void _irql_check_min(KIRQL min_irql, const char *caller)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL cur = pcpu->current_irql;

    if (cur < min_irql) {
        void *chain[IRQL_VIOLATION_CHAIN] = { 0 };
        irql_record_violation(pcpu, (uint64_t)cur, (uint64_t)min_irql);
        irql_violation_chain(cur, chain);
        klog(LOG_ERROR, "irql",
             "IRQL violation in %s: CPU %u at IRQL %u, min required %u, from %p <- %p <- %p",
             caller ? caller : "?",
             (uint64_t)pcpu->cpu_id, (uint64_t)cur, (uint64_t)min_irql,
             (uint64_t)(uintptr_t)chain[0], (uint64_t)(uintptr_t)chain[1],
             (uint64_t)(uintptr_t)chain[2]);
    }
}

/* ---- Forced lower (unbalanced, no matching saved raise) ------------------- */

void KeLowerIrqlForced(KIRQL level, const char *reason)
{
    struct per_cpu_data *pcpu = smp_this_cpu();
    KIRQL cur = pcpu->current_irql;

    /* A forced lower must actually lower. If `level` is ABOVE current it is a
     * contract violation (a raise dressed as a forced lower) -- count it and do
     * NOT perform it (KeLowerIrql would clamp + log a monotonic violation). */
    if (level > cur) {
        irql_record_violation(pcpu, (uint64_t)cur, (uint64_t)level);
        klog(LOG_ERROR, "irql",
             "KeLowerIrqlForced(%s): CPU %u target %u > current %u -- ignored",
             reason ? reason : "?", (uint64_t)pcpu->cpu_id,
             (uint64_t)level, (uint64_t)cur);
        return;
    }

    __atomic_fetch_add(&pcpu->irql_forced_lowers, 1u, __ATOMIC_RELAXED);
    if (cur != level)
        klog(LOG_DEBUG, "irql", "forced lower CPU %u: %u -> %u (%s)",
             (uint64_t)pcpu->cpu_id, (uint64_t)cur, (uint64_t)level,
             reason ? reason : "?");
    KeLowerIrql(level);
}

/* ---- Telemetry health dump ----------------------------------------------- */

void irql_telemetry_dump(void)
{
    uint32_t i, online = 0;
    uint64_t total_viol = 0, total_forced = 0;

    /* Iterate ALL slots and filter on is_online via an acquire-load -- do NOT
     * treat smp_cpu_count() as a dense [0,n) bound: AP bringup can leave SPARSE
     * logical slots (an abandoned AP below a live one), so a count-bounded loop
     * could skip an online high-slot CPU and read an offline low slot, falsely
     * reporting a clean health signal exactly on degraded SMP. is_online is the
     * documented single source of truth (release/acquire paired in smp.c). The
     * counters are read with relaxed atomics, pairing with the writers. */
    for (i = 0; i < MAX_CPUS; i++) {
        struct per_cpu_data *c = smp_get_cpu(i);
        if (!c || !__atomic_load_n(&c->is_online, __ATOMIC_ACQUIRE))
            continue;
        total_viol   += __atomic_load_n(&c->irql_violations, __ATOMIC_RELAXED);
        total_forced += __atomic_load_n(&c->irql_forced_lowers, __ATOMIC_RELAXED);
        online++;
    }
    klog(LOG_INFO, "irql",
         "telemetry: %u IRQL contract violations, %u forced lowers across %u online CPUs",
         total_viol, total_forced, (uint64_t)online);
}
