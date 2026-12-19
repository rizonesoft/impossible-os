/* ============================================================================
 * boot_desktop.c -- Phase 3: User Platform
 *
 * Scheduler, IPC, exec loader, boot tests (debug-only), fonts, icons,
 * cursors, window manager, desktop, cmd.exe, compositor.
 * The kernel is fully operational before this phase; failures fall back
 * to a text console, not BSOD.
 *
 * Provides: boot_phase3() and the legacy boot_desktop_init() wrapper.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/klog.h"
#include "kernel/gdt.h"   /* bsp_entry_stack_peak_used -- boot-complete margin report */
#include "kernel/entropy.h"
#include "kernel/csprng.h"
#include "kernel/cpuid_platform.h"
#include "kernel/mm/boot_stack.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/boot_reserved.h"
#include "kernel/boot_version.h"
#include "kernel/boot_load_status.h"
#include "kernel/panic.h"
#include "kernel/timer.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/drivers/ahci.h"
#include "kernel/drivers/watchdog.h"
#include "kernel/sched/task.h"
#include "registry.h"
#include "kernel/sched/workqueue.h"
#include "kernel/sched/syscall.h"
#include "kernel/env.h"
#include "kernel/tunables.h"
#include "kernel/quota/quota.h"
#include "kernel/policy_lock.h"
#include "kernel/boot_status.h"
#include "kernel/config.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/nt_misc.h"   /* nt_misc_atoms_init -- atom table backing */
#include "kernel/pe.h"
#include "kernel/boot_halt.h"
#include "kernel/etw.h"
#include "kernel/boot_splash.h"
#include "kernel/boot_timing.h"
#include "kernel/sched/dpc.h"
#include "kernel/hw_dump.h"
#include "kernel/boot_init.h"
#include "kernel/boot_progress.h"
#include "kernel/boot_halt.h"
#include "kernel/boot_recovery.h"
#include "kernel/acpi.h"
#include "kernel/boot_info.h"
#include "kernel/uefi_runtime.h"
#include "kernel/seed_file.h"
#include "desktop/wm.h"
#include "desktop/font.h"
#include "font_mgr.h"
#include "icon_store.h"
#include "gfx.h"
#include "cursor.h"
#include "desktop/desktop.h"
#include "desktop/terminal.h"
#include "desktop/gallery.h"
#include "desktop/controls.h"
#include "kernel/fs/vfs.h"
#include "kernel/elf.h"
#include "kernel/ipc/pipe.h"
#include "libc/string.h"   /* snprintf for the flush-progress splash line */
#include "kernel/ipc/alpc.h"
#include "kernel/main/shell_loader.h"
#include "main/main_internal.h"
#include "kernel/smp.h"               /* crash_test=4: pick an online AP */
#include "kernel/drivers/lapic.h"       /* crash_test=4: lapic_send_nmi */

/* crash_test=5/6: how long this CPU waits for the AP to reach its ordering
 * point. 2^27 `pause`s is about a second on current parts; the AP gets there in
 * microseconds unless its NMI was lost, which the timeout then reports. */
#define CRASH_TEST_ORDER_SPINS  (1u << 27)

/* ---- Phase 3 ------------------------------------------------------------ */

/* Splash progress callback for the boot-end forced klog flush: shows
 * "Writing boot log... N/M entries" on the splash diagnostic line so a slow USB
 * drain looks alive. boot_splash_diag() no-ops once the splash is finished. */
static void boot_flush_splash_progress(uint32_t written, uint32_t total)
{
    char msg[64];
    if (snprintf(msg, sizeof(msg), "Writing boot log... %u/%u entries",
                 (unsigned)written, (unsigned)total) > 0)
        boot_splash_diag(msg);
}

void boot_phase3(void)
{
    /* --- Scheduler: requires HEAP + TIMER --- */
    if (!kernel_subsystem_ready(SUBSYS_HEAP) ||
        !kernel_subsystem_ready(SUBSYS_TIMER)) {
        boot_recovery_info_t ri = { SUBSYS_SCHED, POST16_SCHED_OK, BOOT_FATAL, 3 };
        kernel_subsystem_dump();
        boot_recovery_action_t act = boot_recovery_show(&ri);
        boot_recovery_act(act);   /* POWEROFF->shutdown, RETRY->reboot; CONSOLE/other fall to halt */
        boot_halt("HEAP or TIMER not ready -- cannot init scheduler");
    }
    /* --- DPC subsystem: per-CPU queues for deferred ISR work --- */
    {
        extern void dpc_init(void);
        dpc_init();
    }

    boot_splash_status("Initializing scheduler...");
    POST16(POST16_SCHED);
    task_init();
    POST16(POST16_SCHED_OK);
    kernel_subsystem_set_ready(SUBSYS_SCHED, true);
    boot_progress(3, "SCHED", POST16_SCHED_OK);

    /* Assign the SYSTEM primary token to PID 0 now that the scheduler and PID 0
     * exist and ObpTokenType is registered (ob_init, prior phase). This must
     * precede any later task creation (DPC worker, kworker pool) so descendants
     * inherit a non-NULL primary token at fork/create time. */
    task_assign_initial_token();

    /* Seed PID 0's environment block from the Registry (or a hardcoded fallback
     * if registry population failed). Registry is up (Phase 2) by now, so the
     * full default set lands. (Descendants are DESIGNED to inherit it via
     * env_copy at creation, but that wiring is not live yet -- owned by
     * TODO-12 s7; children do not inherit today.) */
    env_init_kernel_task();

    ahci_enable_events();  /* safe now: yield handler registered */

    /* Start the threaded DPC worker (needs scheduler). Unconditional at boot so
     * a threaded DPC queued from any IRQL always has a worker to drain it. Without
     * one, ACPI and quota events are queued for ever and a flush of the
     * queues ends in a bugcheck, so a boot that cannot make it stops here. */
    {
        extern void dpc_start_threads(void);
        extern int dpc_worker_started(void);
        dpc_start_threads();
        if (!dpc_worker_started())
            boot_halt("the DPC worker did not start -- no room for a task at boot");
    }

    /* Start the system worker thread pool (long-period periodic monitors) and,
     * ONLY if the worker actually started, register the post-boot SecureBoot
     * drift monitor (5-minute cadence) -- otherwise a registered monitor with no
     * worker would falsely report "armed" while never running. */
    {
        extern int kworker_init(void);
        extern void uefi_secureboot_register_monitor(void);
        extern void mono_clock_watchdog_init(void);
        extern void ke_ntp_discipline_init(void);
        if (kworker_init() == 0) {
            uefi_secureboot_register_monitor();
            /* Clocksource drift watchdog: demotes an unstable TSC to HPET/PMTMR.
             * No-op unless TSC is active with an independent reference. */
            mono_clock_watchdog_init();
            /* NTP continuous wall-time discipline applier: consumes stored
             * freq/slew into the wall clock. No-op unless a correction is set. */
            ke_ntp_discipline_init();
        }
        /* Also when the worker has not started: one that starts late runs it. */
        ahci_start_registry_jobs();
    }

    /* Boot-time self-benchmark + auto-tune (TODO-09 S14): measures memory/SIMD/
     * scheduling characteristics, persists them in HKLM\SYSTEM\HwProfile, and
     * tunes SIMD dispatch to the host. Scheduler is armed (task_init) and the
     * registry is up (Phase 2); the compositor has not started. BSP-only,
     * never fails the boot. */
    {
        extern void hw_profile_init(void);
        hw_profile_init();
    }

    /* Create the system work queue (needed by NIC driver and deferred heap growth reports) */
    {
        extern workqueue_t *sys_wq;
        workqueue_t *wq;
        scheduler_enable();
        wq = workqueue_create("sys_wq");
        __atomic_store_n(&sys_wq, wq, __ATOMIC_RELEASE);
        scheduler_disable();
        if (wq) {
            klog(LOG_DEBUG, "wq", "sys_wq created");
            heap_flush_growth_report();
        } else {
            klog(LOG_ERROR, "wq", "sys_wq creation FAILED");
        }
    }

    /* Register the runtime tunable registry's core knobs now that the work
     * queue exists (deferred tunable callbacks enqueue onto sys_wq). */
    kernel_tunables_register_core();

    /* Per-user quota default caps. These live with the tunables (not with the
     * Phase 2 taxonomy validation) because registration must follow the work
     * queue: a change callback re-limits every live USER block and may be
     * dispatched deferred. USER blocks created before this point keep the
     * taxonomy default; a later boot.conf or runtime set fires the callback and
     * re-limits them, so the window costs no enforcement. */
    quota_config_register_tunables();

    /* Arm quota pressure publication. Must follow BOTH knf_init (Phase 2, the
     * publication states live in the notification namespace) and
     * dpc_start_threads above (the deferred publisher is a threaded DPC, and
     * arming before a worker exists would leave records queued with nothing to
     * drain them). The pressure state machine itself has been recording since
     * the first charge; this is the point transport becomes available. */
    {
        extern void quota_pressure_init(void);
        quota_pressure_init();
    }

    /* Arm deferred obligation completion. Same dependency as pressure
     * publication and for the same reason -- the drain is a threaded DPC, so
     * arming before dpc_start_threads would leave obligations queued with no
     * worker to complete them. Until this point a raised-IRQL return completes in
     * place, which is correct but unbounded; quota_ledger_deferrals_forced()
     * counts how many did. */
    {
        extern void quota_ledger_init(void);
        quota_ledger_init();
    }

    /* Register the core feature flags (resolution uses the cmdline + cohort +
     * Secure Boot state, all available by this point). */
    {
        extern void kernel_features_register_core(void);
        kernel_features_register_core();
    }

    /* Register the core security policies and seal the phases whose boot
     * milestones have already passed by Phase 3: the security reference monitor
     * and the registry-sourced policy merge are both complete here, so lockdown
     * level, KASLR/SMEP-SMAP/KPTI, Secure Boot, CI mode, and the boot verifier
     * become immutable (downgrade-blocked). The debugger lockout seals later at
     * POST_USER_MODE, just before the compositor reaches user mode. */
    if (kernel_policy_register_core() != 0)
        boot_halt("policy lock core registration failed -- refusing to seal an incomplete policy plane");
    /* Resolve the boot-status policy + acceptance ledger and register its
     * policy rows BEFORE the POST_REGISTRY seal so they lock with the rest of
     * the boot-critical policy (stricter-only at runtime). Loads the prior-boot
     * durable record for the rollback / recovery-escalation consumers. */
    boot_status_init();
    kernel_policy_lock_phase_advance(POLICY_PHASE_POST_SECURITY_INIT);
    kernel_policy_lock_phase_advance(POLICY_PHASE_POST_REGISTRY);

    /* --- IPC init (pipe, shmem, signal, alpc) --- */
    /* shmem_create inits lazily; pipe_create does NOT, and has not since
     * TODO-33 s15 moved the pipe pool off .bss -- pmm_alloc_pages_hhdm's
     * caller contract forbids allocating on a post-scheduler call path, so
     * pipe_create() now refuses on an un-initialised pool and THIS call is
     * the only thing that makes pipes work. Explicit pipe_init also gives the
     * sequencing a uniform entry point. Entry POST is written before init so
     * a hang/fault inside pipe_init/alpc_init shows the IPC stage rather than
     * the prior SCHED milestone. Fatal-severity policy for both is documented
     * at the ipc_rc computation below. */
    {
        POST16(POST16_IPC);
        boot_result_t pipe_rc = pipe_init();
        boot_result_t alpc_rc = alpc_init();
        /* pipe and ALPC are both all-or-nothing for boot: pipe is the global
         * IPC invariant, and alpc_port_init() declares its failures
         * non-recoverable (a partial ObpAlpcPortType / \RPC Control state
         * that the NtAlpc handlers registered unconditionally below would
         * then expose to callers). A fatal from either halts via the
         * recovery screen rather than advertising a half-initialized IPC
         * subsystem as ready. */
        boot_result_t ipc_rc =
            (pipe_rc == BOOT_FATAL || alpc_rc == BOOT_FATAL) ? BOOT_FATAL
          : (pipe_rc == BOOT_DEGRADED || alpc_rc == BOOT_DEGRADED) ? BOOT_DEGRADED
          : BOOT_OK;
        if (ipc_rc == BOOT_FATAL) {
            boot_recovery_info_t ri = { SUBSYS_IPC, POST16_IPC, BOOT_FATAL, 3 };
            kernel_subsystem_dump();
            boot_recovery_action_t act = boot_recovery_show(&ri);
            boot_recovery_act(act);   /* POWEROFF->shutdown, RETRY->reboot; CONSOLE/other fall to halt */
            boot_halt("IPC init failed -- pipe or ALPC unrecoverable");
        }
        if (ipc_rc == BOOT_DEGRADED)
            klog(LOG_WARN, "boot", "IPC subsystem degraded");
        kernel_subsystem_apply_result(SUBSYS_IPC, ipc_rc);
    }
    POST16(POST16_IPC_OK);
    boot_progress(3, "IPC", POST16_IPC_OK);

    /* --- Syscall handler + SSDT --- */
    boot_splash_status("Initializing syscalls...");
    ssdt_init();
    if (!syscall_init_fast())
        boot_halt("SYSCALL/SYSRET MSR verification failed on BSP");
    syscall_init();  /* keep INT 0x80 + INT 0x2E paths active */

    /* --- NT syscall migration (NtXxx wrappers for existing SYS_* calls) --- */
    {
        extern void nt_syscall_register_ssdt(void);
        extern void nt_process_register_ssdt(void);
        extern void nt_sync_register_ssdt(void);
        extern void nt_memory_register_ssdt(void);
        extern void nt_registry_register_ssdt(void);
        extern void nt_token_register_ssdt(void);
        extern void nt_namespace_register_ssdt(void);
        extern void nt_section_register_ssdt(void);
        extern void nt_timer_register_ssdt(void);
        extern void nt_misc_register_ssdt(void);
        extern int  nt_lpc_register_ssdt(void);
        extern int  nt_alpc_register_ssdt(void);
        extern int  nt_audit_register_ssdt(void);
        extern int  csprng_register_ssdt(void);
        extern int  nt_env_register_ssdt(void);
        extern void pledge_register_ssdt(void);
        extern void nt_job_register_ssdt(void);
        int reg_failures;
        nt_syscall_register_ssdt();
        nt_process_register_ssdt();
        nt_sync_register_ssdt();
        nt_memory_register_ssdt();
        nt_section_register_ssdt();
        nt_registry_register_ssdt();
        nt_token_register_ssdt();
        nt_namespace_register_ssdt();
        nt_timer_register_ssdt();
        /* Back the atom table BEFORE publishing the atom syscall handlers just
         * below: nt_misc_register_ssdt() registers them unconditionally, so an
         * unbacked table would leave callable handlers over a NULL pointer.
         * A failure here is not fatal to boot -- the handlers stay registered
         * and fail closed with STATUS_INSUFFICIENT_RESOURCES -- but it is a
         * real degradation, so say so on the log. */
        if (nt_misc_atoms_init() != STATUS_SUCCESS)
            klog(LOG_ERROR, "boot", "Atom table unbacked -- atom syscalls degraded");
        nt_misc_register_ssdt();
        pledge_register_ssdt();
        nt_job_register_ssdt();
        /* Normalize every registrar to a 0/1 failure flag before summing: some
         * return raw ssdt_register() results (-1 on failure) while others return
         * nonnegative failure counts, so a mixed-sign sum could otherwise cancel
         * to zero and let boot continue with missing SSDT handlers. */
        reg_failures  = (nt_lpc_register_ssdt()   != 0);
        reg_failures += (nt_alpc_register_ssdt()  != 0);
        reg_failures += (nt_audit_register_ssdt() != 0);
        reg_failures += (csprng_register_ssdt()   != 0);
        reg_failures += (nt_env_register_ssdt()   != 0);
        if (reg_failures != 0) {
            klog(LOG_ERROR, "boot",
                 "SSDT registration failures: %d -- aborting boot",
                 (uint64_t)reg_failures);
            boot_halt("SSDT registration failed");
        }

        /* PE export tables feed binary-search import resolution; a
         * single unsorted entry silently breaks NTAPI lookup for every
         * user-mode process. Assert at boot (not just under KERNEL_TESTS)
         * so release builds cannot ship with a regressed ordering. */
        {
            int pe_violations = pe_exports_sorted_check();
            if (pe_violations != 0) {
                klog(LOG_ERROR, "boot",
                     "PE export table unsorted (%d violations) -- aborting",
                     (uint64_t)pe_violations);
                boot_halt("PE export table unsorted");
            }
        }
    }

    /* --- ETW tracing subsystem --- */
    etw_init();
    etw_register_ssdt();

    /* --- Timer resolution management --- */
    {
        extern void timer_resolution_init(void);
        extern void timer_resolution_register_ssdt(void);
        timer_resolution_init();
        timer_resolution_register_ssdt();
    }

    /* --- Time syscalls --- */
    {
        extern void wall_clock_register_ssdt(void);
        wall_clock_register_ssdt();
    }

    /* --- UEFI firmware variable syscalls --- */
    {
        extern void uefi_register_ssdt(void);
        uefi_register_ssdt();
    }

    /* The last registrar has run. A program built on the published contract
     * must not find one of its services missing. */
    {
        int svc = ssdt_check_contract();

        if (svc >= 0) {
            klog(LOG_ERROR, "boot", "service 0x%x is not registered as the contract says", (uint64_t)svc);
            boot_halt("SSDT does not match the ABI contract");
        }
    }

    /* --- Exec loader (ELF/PE/EIF format handlers) --- */
    /* Entry POST before init so a fault inside exec_init attributes to the
     * EXEC stage. ELF-registration failure is fatal (no native loader = no
     * userspace); an optional-format failure (EIF/PE) only degrades. */
    {
        extern boot_result_t exec_init(void);
        POST16(POST16_EXEC);
        boot_result_t exec_rc = exec_init();
        if (exec_rc == BOOT_FATAL) {
            boot_recovery_info_t ri = { SUBSYS_EXEC, POST16_EXEC, BOOT_FATAL, 3 };
            kernel_subsystem_dump();
            boot_recovery_action_t act = boot_recovery_show(&ri);
            boot_recovery_act(act);   /* POWEROFF->shutdown, RETRY->reboot; CONSOLE/other fall to halt */
            boot_halt("exec init failed -- no binary loader available");
        }
        if (exec_rc == BOOT_DEGRADED)
            klog(LOG_WARN, "boot",
                 "exec subsystem degraded (some formats unavailable)");
        kernel_subsystem_apply_result(SUBSYS_EXEC, exec_rc);
    }
    POST16(POST16_EXEC_OK);
    boot_progress(3, "EXEC", POST16_EXEC_OK);

    /* --- Boot tests (debug=1 only) --- */
    boot_tests_run();

    /* Cumulative boot-stack peak, taken AFTER the deepest thing that ever
     * runs on this stack. The Phase 1 reading covers only the cheap half:
     * everything up to the scheduler handing threads their own stacks
     * executes here, and the in-kernel test runner is by far the deepest of
     * it. Sizing the run from the Phase 1 number alone is exactly the mistake
     * this second reading exists to prevent -- it was caught by a real
     * guard-page panic, not by inspection (TODO-10 sec32). */
    (void)boot_stack_measure("cumulative to desktop");

    /* --- Fonts, icons, cursors --- */
    klog(LOG_DEBUG, "", "");
    klog(LOG_DEBUG, "", "--- Desktop ----------------------------------------------------------------");

    boot_splash_status("Flushing boot log...");
    klog_disk_flush();

    /* Runtime crash test -- crash_test=1 in boot.conf. Matched exactly, not
     * for truthiness: crash_test=2 selects the LATE pre-compositor site
     * further down, and a truthy test here would fire first and never let
     * that boot reach it. */
    if (g_boot_info.config.crash_test == 1) {
        extern void panic_screen(struct interrupt_frame *frame,
                                 uint64_t error_code,
                                 const char *description,
                                 const char *file, uint32_t line);
        klog(LOG_WARN, "boot", "crash_test=1 -- triggering deliberate BSOD");
        panic_screen((struct interrupt_frame *)0, 0xDEAD,
                     "CRASH_TEST: Deliberate panic for testing",
                     __FILE__, __LINE__);
    }
    else if (g_boot_info.config.crash_test == 3) {
        /* The same early site, with a description AND a file pointer that
         * fault on their first byte: the corruption being reported has
         * reached the panic strings themselves. The boot passes only if the
         * BSOD still renders both placeholders and the crash dump still
         * lands, which no unit test can observe (they cannot call
         * panic_screen). Driven by SMOKE_CRASH_TEST=bad-strings. */
        extern void panic_screen(struct interrupt_frame *frame,
                                 uint64_t error_code,
                                 const char *description,
                                 const char *file, uint32_t line);
        klog(LOG_WARN, "boot",
             "crash_test=3 -- triggering deliberate BSOD with unreadable panic strings");
        panic_screen((struct interrupt_frame *)0, 0xDEAD,
                     PANIC_FAULTING_STR_PTR, PANIC_FAULTING_STR_PTR, __LINE__);
    }
    else if (g_boot_info.config.crash_test == 7) {
        /* A crash whose disk dump never returns. What it logged has to reach
         * the next boot all the same. Driven by SMOKE_CRASH_TEST=abandon. */
        extern void panic_screen(struct interrupt_frame *frame,
                                 uint64_t error_code,
                                 const char *description,
                                 const char *file, uint32_t line);
        klog(LOG_WARN, "boot",
             "crash_test=7 -- triggering deliberate BSOD whose disk dump is abandoned");
        panic_fixture_abandon_dump();
        panic_screen((struct interrupt_frame *)0, 0xDEAD,
                     "CRASH_TEST: Deliberate panic without a disk",
                     __FILE__, __LINE__);
    }
    else if (g_boot_info.config.crash_test == 9) {
        /* A real stack overflow: run the BSP ring-0 entry stack (idle here,
         * no ring 3 yet) off its bottom. The push into the guard faults, the
         * #PF has no stack to land on, and the CPU raises #DF on its IST
         * stack, whose panic must name the guard. Driven by
         * SMOKE_CRASH_TEST=stack-guard. */
        klog(LOG_WARN, "boot", "crash_test=9 -- overflowing the BSP entry stack into its guard");
        __asm__ volatile("cli\n\t"
                         "mov %0, %%rsp\n"
                         "1: push $0\n\t"
                         "jmp 1b"
                         :: "r"((uint64_t)bsp_entry_stack_base() + 64u) : "memory");
        __builtin_unreachable();
    }
    else if ((g_boot_info.config.crash_test >= 4 &&
              g_boot_info.config.crash_test <= 6) ||
             g_boot_info.config.crash_test == 8) {
        /* Two CPUs panic at once: an NMI makes one online AP raise
         * KeBugCheckExFrame(MANUALLY_INITIATED_CRASH) through
         * nmi_crash_handler while this CPU panics here, so both race the
         * panic owner claim and the cross-boot evidence record. Each prints
         * its reason with its CPU, and the loser prints that it parked.
         * Driven by the SMOKE_CRASH_TEST=double* legs on 2 CPUs. The value
         * picks the ORDERING, so each one is forced rather than left to luck:
         *   4  race: NMI, then panic here at once (this CPU usually wins);
         *   5  the AP wins: wait until it has claimed the panic owner;
         *   6  split: the AP takes the evidence record and is held before its
         *      owner claim, so this CPU wins terminal while the AP owns the
         *      record first; the terminal winner then replaces it, so the
         *      next boot's record names this CPU's STOP 0xDEAD;
         *   8  split, and the machine resets where the log save begins: the
         *      record has to name this CPU's STOP by then.
         * With no second online CPU it says so and panics alone, which those
         * legs then fail on. */
        extern void panic_screen(struct interrupt_frame *frame,
                                 uint64_t error_code,
                                 const char *description,
                                 const char *file, uint32_t line);
        uint32_t ct = g_boot_info.config.crash_test;
        struct per_cpu_data *self = smp_this_cpu();
        struct per_cpu_data *ap = (struct per_cpu_data *)0;

        for (uint32_t cpu = 0; cpu < MAX_CPUS && !ap; cpu++) {
            struct per_cpu_data *pc;

            if (!smp_cpu_is_online(cpu))
                continue;
            pc = smp_get_cpu(cpu);
            if (pc && pc != self)
                ap = pc;
        }
        if (ap) {
            uint32_t want = (ct == 5) ? PANIC_FIXTURE_OWNER_CLAIMED
                          : (ct >= 6) ? PANIC_FIXTURE_HELD : 0u;
            uint32_t spins = 0;

            if (ct >= 6)
                panic_fixture_hold_claim(ap->lapic_id);
            if (ct == 8)
                panic_fixture_reset_at_save();
            klog(LOG_WARN, "boot",
                 "crash_test=%u -- NMI to CPU %u (apic %u), then a BSOD here",
                 (uint64_t)ct, (uint64_t)ap->cpu_id, (uint64_t)ap->lapic_id);
            lapic_send_nmi((uint8_t)ap->lapic_id);
            while (want && (panic_fixture_state() & want) != want &&
                   spins < CRASH_TEST_ORDER_SPINS) {
                __asm__ volatile ("pause" ::: "memory");
                spins++;
            }
            if (want && (panic_fixture_state() & want) != want)
                klog(LOG_ERROR, "boot",
                     "crash_test=%u: CPU %u never reached the ordering point; "
                     "panicking anyway", (uint64_t)ct, (uint64_t)ap->cpu_id);
        } else {
            klog(LOG_ERROR, "boot",
                 "crash_test=%u needs a second online CPU; panicking on this one alone",
                 (uint64_t)ct);
        }
        panic_screen((struct interrupt_frame *)0, 0xDEAD,
                     "CRASH_TEST: Deliberate panic racing a second CPU",
                     __FILE__, __LINE__);
    }
    else if (g_boot_info.config.crash_test != 0 &&
             g_boot_info.config.crash_test != 2) {
        /* Say so rather than booting normally. Before the exact-match
         * narrowing above, ANY nonzero value fired this site, so an
         * operator typo was self-evident; now 10-255 are handled by
         * nobody and the knob would just look broken. */
        klog(LOG_WARN, "boot",
             "crash_test=%u is not a known crash site (0=off, 1=here, "
             "2=pre-first-composite, 3=here with unreadable strings, "
             "4-6=here racing a second CPU, 7=here with the dump abandoned, 8=6 reset at the log save, "
             "9=a stack run into its guard) -- "
             "no crash will be triggered",
             (uint64_t)g_boot_info.config.crash_test);
    }

    boot_splash_tick();
    boot_splash_status("Loading fonts...");
    POST16(POST16_FONTS);
    ttf_mgr_init();
    POST16(POST16_FONTS_OK);

    boot_splash_tick();
    boot_splash_status("Loading resources...");
    POST16(POST16_ICONS);
    icon_store_init();
    POST16(POST16_ICONS_OK);

    POST16(POST16_CURSORS);
    cursor_init();
    POST16(POST16_CURSORS_OK);

    /* --- Window manager + desktop --- */
    klog(LOG_DEBUG, "boot", "--- Phase: desktop & WM ---");
    boot_splash_tick();
    boot_splash_status("Almost ready...");
    wm_init();
    POST16(POST16_DESKTOP);
    desktop_init();
    /* Frame-backed window-control pool (TODO-33 s13); degrades rather than
     * halts on OOM, so no POST16/failure check here -- ctrl_ready() is the
     * degraded-status surface consumers (gallery_open()) check. */
    ctrl_init();
    POST16(POST16_DESKTOP_OK);

    /* Finish boot splash and stop timer-driven spinner */
    timer_unregister_tick_callback();
    /* Re-post the degraded-randomness warning LAST on the splash diag
     * line: Phase-2 storage diagnostics reuse and clear that line, so
     * the Phase-1 post from early_entropy_init() may already be gone.
     * The credited class is final (Phase-3 carryover absorbs at Q_LOW). */
    if (csprng_credited_class() == ENTROPY_CLASS_DEGRADED)
        boot_splash_diag("WARNING: degraded randomness -- no hardware "
                         "entropy source credited");
    /* Surface an unexpected-shutdown notice if the previous boot crashed
     * (section 5). No toast infra exists; the splash diag line is the visible
     * surface and serial klog is authoritative. The full record is written to
     * X:\Crash\last-panic.txt below. */
    if (panic_had_previous_crash()) {
        /* Point the operator at the SAME path panic.c actually wrote to:
         * X:\Crash\ when BlackBox is mounted, else the C:\ fallback. A
         * hardcoded X:\ hint would misdirect on a BlackBox-absent boot. */
        extern int klog_using_blackbox;
        const char *pp = klog_using_blackbox
            ? "X:\\Crash\\last-panic.txt"
            : "C:\\Impossible\\System\\Logs\\last-panic.txt";
        char msg[96];
        const char *pre = "NOTICE: system shut down unexpectedly -- see ";
        int mp = 0, j;
        for (j = 0; pre[j] && mp < (int)sizeof(msg) - 1; j++) msg[mp++] = pre[j];
        for (j = 0; pp[j] && mp < (int)sizeof(msg) - 1; j++) msg[mp++] = pp[j];
        msg[mp] = '\0';
        boot_splash_diag(msg);
        klog(LOG_WARN, "boot",
             "[PANIC] previous boot crashed; evidence -> %s", pp);
    }
    boot_splash_finish();

    /* Boot complete timing */
    {
        uint64_t ms = system_get_ticks() * 10;
        klog(LOG_INFO, "boot",
             "Boot complete in %u.%03us (PIT uptime from interrupt init)",
             (uint64_t)(ms / 1000), (uint64_t)(ms % 1000));
    }

    /* BSP ring-0 entry stack margin (bare-metal hardening: BSP entry-stack
     * guard), sampled once at boot completion.
     *
     * The SAMPLING POINT is named in the line, not left implicit, and the
     * reading is phrased as what was OBSERVED rather than as what it implies.
     * An earlier wording said 0 meant "the first user process has not run
     * yet"; that is false on a test boot, where boot_tests_run() has already
     * executed 17 user-mode binaries by this point. The scanner is also a lower
     * bound by construction, so 0 says only that no scanned qword differs from
     * the poison value at this sample -- not that the stack was provably never
     * entered. The expected reading is still 0, because the scheduler installs
     * each thread's own kernel_rsp over TSS.rsp0 on its first switch and this
     * stack is the fallback almost nothing arrives on.
     *
     * And an unguarded run is reported as UNAVAILABLE rather than as a full
     * margin: the poison fill is skipped when the guard install degrades, so
     * bsp_entry_stack_peak_used() would return the same 0 and the line would
     * claim 16 KiB of proven headroom it never measured. */
    if (!bsp_entry_stack_guarded()) {
        klog(LOG_WARN, "cpu",
             "BSP entry stack peak: unavailable (run is unguarded, so it was "
             "never poisoned -- no watermark exists)");
    } else {
        uint32_t peak = bsp_entry_stack_peak_used();
        klog(LOG_INFO, "cpu",
             "BSP entry stack peak at boot completion: %u of %u bytes used "
             "(%u bytes margin; 0 = no non-poison qword observed at this "
             "sampling point)",
             (uint64_t)peak, (uint64_t)BSP_ENTRY_STACK_SIZE,
             (uint64_t)(BSP_ENTRY_STACK_SIZE - peak));
    }

    boot_progress(3, "DESKTOP_READY", POST16_DESKTOP_OK);
    kernel_subsystem_set_ready(SUBSYS_DESKTOP, true);

    /* Run deferred non-critical inits inline. These include VirtIO/VBox
     * mouse drivers needed for absolute cursor positioning. Running on a
     * thread caused them to never execute (thread starved by compositor). */
    boot_run_deferred();

    /* Surface FAILED/DEGRADED subsystem loads (section 11) AFTER deferred init
     * so the summary reflects the COMPLETE record -- deferred network/input
     * outcomes are recorded inside boot_run_deferred(). Serial klog is the
     * authoritative triage channel; boot_splash_diag is best-effort (a no-op
     * once the splash is inactive). The full per-entry log lands in
     * X:\Diag\boot-load-status.txt below. */
    boot_load_status_report_summary();

    /* NVRAM write: Phase 3 complete -- boot succeeded.
     * Must be here, not later -- on bare metal the compositor may crash
     * (timer interrupt issue), and we need this written before that.
     * This marker is independent of the anti-rollback raise (which now
     * waits for the compositor-steady signal; see boot_rollback.c). */
    boot_post_nvram_write16(POST16_BOOT_OK);

    /* Random-seed carryover: read + verify + reseed + rotate
     * X:\Boot\random-seed.bin (Phase-3 reseed via csprng_add_entropy;
     * the FIRST seed is the Phase-1 staged transcript, and the early
     * boot_info read of the same file format is the seed-handoff
     * section's job). Runs before entropy_report() so the summary line
     * reflects the seed-file source. */
    seed_file_phase3();

    /* One-shot admin external-entropy consume (Win11 ExternalEntropy
     * parity): for an HKLM\SYSTEM\Boot\Entropy\ExternalEntropy value it
     * ABSORBS (destroying the value first) only when registry persistence is
     * inactive (in-memory-only, no on-disk recovery source); a persistent
     * on-disk offering is left untouched and NOT absorbed (deferred to the
     * hive-load wiring). The diagnostics mirror is a separate sub-key, so a
     * deferred offering never appears in it. Runs BEFORE the summary +
     * diagnostics surfaces, so the registry/JSON mirror reflects the
     * post-consume-or-defer counters, not a guaranteed injection. */
    {
        extern void entropy_external_consume(void);
        entropy_external_consume();
    }

    /* Entropy source summary -- one line, WARN when degraded. Collectors
     * land with the early-entropy TODO sections; until then this honestly
     * reports all-none rather than implying randomness we do not have. */
    {
        extern void entropy_report(void);
        entropy_report();
    }

    /* Diagnostics surfaces (mask/quality/class only -- never seed bytes):
     * HKLM\SYSTEM\Boot\Entropy registry mirror + X:\Diag\entropy.json. */
    {
        extern void entropy_populate_registry(void);
        extern void entropy_publish_json(void);
        entropy_populate_registry();
        entropy_publish_json();
    }

    boot_timing_print_steps();
    boot_perf_dump();
    boot_perf_compare();
    /* One line per DPC that crossed the watchdog threshold, with its count and
     * worst case. The per-occurrence warning is burst-limited (3 per routine),
     * so without this a chronic offender would be under-reported rather than
     * over-reported -- suppressing spam must not suppress signal. */
    dpc_watchdog_report();
    boot_perf_save();
    boot_timing_write_report();
    boot_postcode_write_log();
    boot_timeline_dump_json();

    /* Write hardware inventory to X:\Diag\hwdump.txt */
    hw_dump_write_file();

    /* Export the measured-boot TCG event log (parsed in Phase 0) as a
     * CEL-JSON subset now that X:\ is mounted. No-op without a clean parse. */
    {
        extern void tpm_evlog_export_cel(void);
        tpm_evlog_export_cel();
    }

    /* Publish the TPM-rooted boot attestation report (identity + handoff + the
     * SHA-256 quoted PCR bank + quote/AK/EK) for the administrator query class,
     * and delete the unprotected X:\Diag\attestation.json older kernels wrote. */
    {
        extern void tpm_attest_report_publish(void);
        tpm_attest_report_publish();
    }

    /* Boot protocol section 6: dump the boot_reserved region table to
     * X:\Diag\boot-reserved.json so a post-boot user can audit
     * exactly which physical ranges the PMM kept reserved. */
    boot_reserved_blackbox_dump();

    /* Boot protocol section 7: if the prior boot halted on a protocol
     * mismatch, transcribe the NVRAM fault record to
     * X:\Diag\boot-proto-fault.txt and clear the NVRAM slot. No-op
     * if no record exists. */
    boot_version_blackbox_transcribe();

    /* Dump the healthy-boot bootloader build identity (git_sha + build time +
     * label) to X:\Diag\boot-loader-identity.txt for offline triage. */
    boot_loader_identity_dump_to_blackbox();

    /* Per-subsystem boot load/status log (section 11, ntbtlog parity). */
    boot_load_status_dump_to_blackbox();

    /* If the previous boot crashed, emit its forensic record (section 5). */
    panic_evidence_write_blackbox();

    /* Per-boot policy audit JSONL publish + sticky-trigger ack. Reads
     * the v20 audit surface in g_boot_info, composes one line under
     * X:\Boot\history.jsonl, and clears any consumed sticky triggers
     * via uefi_var_set AFTER the file write succeeds. */
    extern void boot_audit_publish(void);
    boot_audit_publish();

    /* The loader published its Boot Loader Interface variables just before the
     * handoff; check the firmware kept them and that they agree with boot_info. */
    {
        extern unsigned int loader_vars_readback(void);
        (void)loader_vars_readback();
    }

    /* Per-entry health-gated mark-good gate. Reads the bootloader's
     * CurBootCtr handoff, runs registered required + wanted checks,
     * writes a one-line record to X:\Boot\health.jsonl, and on a clean
     * pass composes the MarkGood UEFI variable so the next bootloader
     * run can delete the per-entry tries counter file. Layered above
     * the A/B-rollback slot-level mark (unshipped today). */
    {
        extern void boot_health_check_register_defaults(void);
        extern int boot_health_check_run(void);
        boot_health_check_register_defaults();
        (void)boot_health_check_run();
    }

    /* Report degraded subsystems.  Names come from kernel_subsystem_name() --
     * single source of truth in boot_init.c.  Loop bound is SUBSYS_COUNT,
     * not a hard-coded constant, so new SUBSYS_* slots are reported
     * automatically. (Drift caught by Codex 2026-04-08: this used to have
     * a 20-entry copy of the names table and an `i < 20` cap, silently
     * dropping SUBSYS_OB and any slot added after it.) */
    {
        uint64_t mask = kernel_subsystem_degraded_mask();
        if (mask) {
            /* One line, every name: SUBSYS_COUNT (36) names of <= 10 chars
             * plus ", " separators fit in 512 bytes, so the formatter never
             * truncates here; it still marks a cut with ", ..." if the table
             * outgrows the buffer. Runs after boot_run_deferred(), so the
             * deferred NIC/mouse outcomes are included. The desktop toast for
             * this list is owned by the notification-toast roadmap. */
            static char names[512];
            uint32_t n = kernel_subsystem_format_degraded(mask, names,
                                                          (uint32_t)sizeof names);
            klog(LOG_WARN, "boot", "Degraded subsystems (%u): %s",
                 (uint64_t)n, names);
        }
    }

#ifdef KERNEL_TESTS
    /* SMOKE_DEGRADE=fb: the refused display must have stayed untouched from
     * the refusal to here, and the driver must read as an empty surface.
     * Every raw renderer that could paint (VPD, POST display, splash, text
     * console) has run by now; the compositor has not started. */
    if (boot_arg_resolved_ival("test_fail_fb") > 0) {
        extern uint64_t boot_test_fb_refusal_digest;
        uint64_t now = fb_test_vram_digest();
        int empty = fb_is_refused() && !fb_is_ready() &&
                    fb_get_width() == 0 && fb_get_height() == 0 &&
                    fb_get_backbuffer() == (uint32_t *)0;
        /* The load log names WHY: the injected pixel format, not a bare 0. */
        uint16_t why = fb_refusal_reason();
        if (empty && why == FB_REFUSE_PIXEL_FORMAT &&
            now == boot_test_fb_refusal_digest)
            klog(LOG_INFO, "boot", "test_fail_fb: refused display untouched since refusal");
        else
            klog(LOG_ERROR, "boot",
                 "test_fail_fb: refused display WRITTEN, not empty or unattributed "
                 "(empty=%u, reason=%u, digest %p -> %p)",
                 (uint64_t)empty, (uint64_t)why, boot_test_fb_refusal_digest, now);
    }
#endif

    /* Boot-time heap stats */
    {
        uint64_t h_used  = heap_get_used();
        uint64_t h_total = heap_get_total();
        uint64_t pct     = h_total ? (h_used * 100) / h_total : 0;
        klog(LOG_INFO, "heap", "Heap: %u KB used / %u KB total (%u%%)",
               (h_used + 1023) / 1024,
               (h_total + 1023) / 1024,
               pct);
        if (pct > 75)
            klog(LOG_WARN, "heap",
                 "Heap pressure: %u%% used -- risk of silent exhaustion", pct);
    }

    /* --- Demo window --- */
    {
        int demo = wm_create_window("Welcome", 100, 80, 460, 300,
                                     WM_DEFAULT_FLAGS);
        if (demo >= 0) {
            uint32_t *fb = wm_get_framebuffer(demo);
            uint32_t cw = wm_get_client_width(demo);
            uint32_t ch = wm_get_client_height(demo);
            if (fb && cw && ch) {
                gfx_surface_t ws;
                ttf_font_t *fnt;
                gfx_surface_init(&ws, fb, cw, ch, cw);

                wm_fill_rect(demo, 0, 0, cw, ch, 0xFF202020);

                /* Toolbar strip */
                {
                    static const system_icon_t toolbar_icons[] = {
                        ICON_CUT, ICON_COPY, ICON_PASTE,
                        ICON_UNDO, ICON_REDO, ICON_SAVE,
                        ICON_SEARCH, ICON_SETTINGS
                    };
                    int icon_count = 8;
                    int icon_size  = 20;
                    int padding    = 8;
                    int toolbar_y  = 8;
                    int ix;
                    uint32_t toolbar_bg = 0xFF2D2D2D;
                    uint32_t icon_color = 0xFFFFFFFF;

                    gfx_fill_rect(&ws, 0, 0, cw,
                                   icon_size + padding * 2,
                                   toolbar_bg);

                    for (ix = 0; ix < icon_count; ix++) {
                        icon_bitmap_t *bmp = icon_get_variant(
                            toolbar_icons[ix], icon_size,
                            icon_color, ICON_FONT_REGULAR);
                        if (bmp) {
                            int icon_x =
                                padding + ix * (icon_size + padding);
                            icon_draw(&ws, bmp, icon_x, toolbar_y);
                        }
                    }

                    gfx_fill_rect(&ws, 0,
                                   icon_size + padding * 2,
                                   cw, 1, 0xFF383838);
                }

                fnt = ttf_get(FONT_UI_BOLD, 20);
                if (fnt)
                    ttf_draw_string(&ws, fnt, 20, 56,
                                    "Welcome to Impossible OS!",
                                    0xFF60CDFF);

                fnt = ttf_get(FONT_UI, 14);
                if (fnt)
                    ttf_draw_string(&ws, fnt, 20, 86,
                                    "Fluent System Icons loaded from TTF",
                                    0xFFB0B0B0);
            }
        }
    }

    /* --- Terminal + Gallery --- */
    terminal_open();
    gallery_open();

    /* Firmware-table inventory JSON publish to X:\Diag\firmware-
     * tables.json runs BEFORE task_create + scheduler_enable so its
     * file I/O happens on the BSP main thread (not racing against
     * cmd.exe loading) AND its diagnostic logs are captured by
     * scripts/test-smoke.sh which tears down once "Boot complete"
     * appears.  BlackBox VFS+IXFS are mounted by Phase 3 when this
     * runs.  Failure is logged but does not block userland entry. */
    {
        extern void firmware_tables_publish_json(void);
        firmware_tables_publish_json();
    }

    /* Firmware-update advisor: load X:\Diag\lvfs-metadata.json (offline
     * cache), join with ESRT, populate HKLM\SOFTWARE\Impossible\
     * FirmwareAdvisor for the desktop notification UX + sysinfo CLI.
     * Read-only -- no UpdateCapsule, no OsIndications, no ESP staging
     * (refusal enforced by firmware_capsule_refused.c sentinel).  Runs
     * here so the registry surface is populated before cmd.exe loads
     * sysinfo.exe.  Cache absent -> degrades to status=unknown. */
    {
        extern void firmware_advisor_init(void);
        firmware_advisor_init();
    }

    /* Boot-error history ring: append the kernel-Phase-3 sentinel.
     * Subsystem _init calls have all returned successfully and userland
     * threads are not yet running; this is the canonical "kernel
     * reached steady state" mark.  Best-effort: a SetVariable failure
     * is logged but does not block userland entry. */
    boot_history_kernel_mark_phase3();

    /* Consolidated boot-health audit JSON: writes X:\Diag\boot-health.json
     * with degraded caps / subsystems / missing capabilities / perf
     * breaches / MAT W^X violations / firmware quirks / recent boot times /
     * Secure Boot state.  Runs LAST among Phase-3 publishers (after
     * firmware-tables, advisor, and the kernel Phase-3 history sentinel)
     * so recent_boot_times reflects the current-boot mark and per-artifact
     * health is not self-incomplete.  Failure is LOG_WARN only -- never
     * blocks userland entry. */
    {
        extern void boot_health_publish_json(void);
        boot_health_publish_json();
    }

    /* Boot-trend rolling regression file -- writes X:\Perf\boot-trend.json
     * with the last 16 boots' per-phase durations and emits BOOT-TREND
     * WARN when a phase's 3-run median grew >15%.  Atomic via
     * vfs_rename_ex.  Failure is LOG_WARN only. */
    {
        extern void boot_trend_publish_json(void);
        boot_trend_publish_json();
    }

    /* Forced final log flush -- the LAST pre-userland point: AFTER all Phase-3
     * publishers and BEFORE task_create(cmd.exe)/scheduler_enable() so NO userland
     * thread runs or races the drain. On slow media the per-subsystem flushes
     * auto-switched to deferred (RAM batching); this single guard-aware forced flush
     * drains the whole boot tail in one batched write and latches deferral off. */
    /* Show flush progress on the splash diagnostic line during the slow-media drain,
     * then clear the cb so post-boot live-mode flushes never touch the finished splash. */
    klog_disk_set_flush_progress_cb(boot_flush_splash_progress);
    klog_disk_flush_all();
    klog_disk_set_flush_progress_cb((klog_flush_progress_fn)0);

    /* Disarm the hardware watchdog at the boot->userland handoff: AFTER the
     * final log flush, BEFORE task_create/scheduler_enable. No runtime petter
     * exists yet, so the desktop must never run with the watchdog armed
     * (no-op unless a WDAT watchdog was armed; readback-verified inside). If
     * disarm cannot be confirmed, halt -- entering the desktop armed would
     * reboot the machine with nothing to pet it. */
    if (hw_watchdog_boot_handoff() != 0)
        boot_halt("HW watchdog disarm failed at boot handoff");

    /* --- Load cmd.exe via task_exec (single PEB allocation path) --- */
    task_create(shell_loader_func, "cmd.exe");

    /* Settings changed from here on are saved as the machine runs. */
    registry_start_saver();

    /* Lower PID 0 from boot/kernel service priority (5) to user priority (20)
     * before yielding to cmd.exe and entering compositor_run(), so the desktop
     * compositor and cmd.exe share level 20 in FIFO round-robin without either
     * starving the other. */
    sched_set_thread_priority(0, 0, SCHED_PRIO_USER);

    scheduler_enable();

    /* Yield to give cmd.exe CPU time to print its banner */
    {
        int i;
        for (i = 0; i < 200; i++)
            yield();
    }

    /* --- Compositor mode gating (TODO-05 headless compositor) ---
     * `compositor=headless` in boot.conf suppresses real VSYNC + fb_swap
     * so tests can drive frames deterministically via
     * compositor_step_frames(N). Refuse the flag on bare metal: the
     * user expects the monitor to show the desktop and headless would
     * silently leave them with a black screen. Hypervisors (QEMU /
     * VBox / WHPX) are the only supported headless platforms. */
    if (g_boot_info.config.compositor == 1) {
        if (platform_get() == PLATFORM_BARE_METAL) {
            /* Route through boot_halt() so a physical monitor actually
             * shows the misconfig message. klog(LOG_FATAL, ...) already
             * halts internally -- calling boot_halt first paints the
             * framebuffer halt screen before klog's own halt trips.
             * Codex [M] review: the prior klog-then-hlt path left
             * the screen black on the only platform where the user
             * needs to see the reason. */
            boot_halt("boot.conf compositor=headless rejected on bare metal "
                      "(physical display present; use compositor=normal)");
        }
        klog(LOG_INFO, "compositor",
             "headless mode enabled via boot.conf (no fb_swap, no VSYNC)");
        compositor_set_headless(1);
    }

    /* Boot init complete: seal boot-only tunables before steady state. */
    kernel_tunable_lock_phase_advance(TUNABLE_PHASE_RUNTIME);

    /* User mode is now reachable via the compositor: seal the final policy
     * phase so the debugger lockout and any POST_USER_MODE policies freeze. */
    kernel_policy_lock_phase_advance(POLICY_PHASE_POST_USER_MODE);

    /* On a debug boot, dump the whole config plane now that EVERY registry is at
     * its final sealed state (tunables RUNTIME-sealed, policy POST_USER_MODE) --
     * a single steady-state, serial-visible support snapshot before the
     * compositor takes over. Secrets redacted; not a panic-path call. */
    {
        const kernel_config_t *cfg_snap = kernel_config_get();
        if (cfg_snap && cfg_snap->debug_enabled)
            config_dump();
    }

    /* crash_test=2 does NOT fire here. Its site is inside the compositor
     * loop, immediately before the first composite -- see compositor.c.
     * Stopping the boot ahead of compositor_run() would leave the entry
     * into the compositor untested, and that is precisely where a
     * relocated anti-rollback raise would hide. */

    /* --- Compositor event loop (never returns) --- */
    POST16(POST16_COMPOSITOR);  /* attribute a crash/hang entering the compositor */
    compositor_run();

    /* Unreachable under normal operation */
    klog(LOG_FATAL, "boot", "compositor_run() returned -- halting");
    for (;;)
        __asm__ volatile ("hlt");
}

/* ---- Legacy wrapper ----------------------------------------------------- */

void boot_desktop_init(void)
{
    boot_phase3();
}
