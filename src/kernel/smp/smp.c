/* ============================================================================
 * smp.c -- SMP bringup (AP startup via INIT/SIPI IPI sequence)
 *
 * Copies the AP trampoline to physical 0x8000, writes the shared data at
 * 0x8E00 once, prepares one bringup record + TSS per AP discovered in the ACPI
 * MADT, sends INIT to all of them, waits once, then SIPIs each in turn.
 *
 * Each AP transitions to long mode in the trampoline, then calls ap_entry()
 * here, which initializes the AP's LAPIC and per-CPU data.
 *
 * Per-CPU data is the static cpu_data[] array in the kernel image (a high
 * image VA). Each CPU's GS base is set via the IA32_GS_BASE MSR to point to
 * its own block, and is read back before the CPU signals READY.
 * ============================================================================ */

#include "kernel/smp.h"
#include "kernel/sched/irql_store.h"
#include "kernel/msr.h"
#include "kernel/cpu_security.h"
#include "kernel/drivers/lapic.h"
#include "kernel/acpi.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/tlb.h"
#include "kernel/mm/kstack.h"
#include "kernel/mm/memmap.h"
#include "kernel/boot_info.h"
#include "kernel/boot_halt.h"
#include "kernel/klog.h"
#include "kernel/barrier.h"
#include "kernel/atomic.h"
#include "kernel/config.h"
#include "kernel/pm.h"         /* pm_idle_c1 -- the AP park loop's halt */
/* The rendezvous is compiled unconditionally, so its headers must be too: with
 * these inside the KERNEL_TESTS block the default (tests-on) build succeeded
 * and the shipping flavor did not. */
#include "kernel/sched/spinlock.h"  /* local_irq_save/restore -- S26 */
#include "kernel/sched/dpc.h"       /* dpc_idle_dispatch -- AP park loop */
#include "kernel/idt.h"        /* idt_register_handler, interrupt_frame -- S26 barrier IPI */
#include "kernel/vectors.h"    /* VECTOR_IPI_RENDEZVOUS -- S26 */
#include "kernel/timer.h"
#include "kernel/time/mono_clock.h"  /* mono_tsc_raw/mono_tsc_hz -- S26 IF=0-safe deadline */
#include "kernel/gdt.h"        /* per-CPU TSS install + selector (S10) */
#include "kernel/boot_timing.h" /* boot_timing_tsc_freq -- bringup delay rate (S10) */
#include "kernel/boot_init.h"   /* POSTCODE_BSP_GS_BAD */
#ifdef KERNEL_TESTS
#include "kernel/topology.h"   /* g_topo_cpu_count -- S27 park-injection check */
#endif

/* ---- External symbols ---- */

/* AP trampoline binary (embedded via objcopy from flat binary).
 * objcopy generates symbols: _binary_ap_trampoline_bin_start/end/size */
extern uint8_t _binary_ap_trampoline_bin_start[];
extern uint8_t _binary_ap_trampoline_bin_end[];

/* Convenience aliases */
#define ap_trampoline_start  _binary_ap_trampoline_bin_start
#define ap_trampoline_end    _binary_ap_trampoline_bin_end

/* BSP's GDT and IDT pointers (from gdt.c and idt.c) */
extern void gdt_get_gdtr(void *out_gdtr);  /* fills 10-byte GDTR */
extern void idt_get_idtr(void *out_idtr);  /* fills 10-byte IDTR */

/* ---- State ---- */

static struct per_cpu_data cpu_data[MAX_CPUS];

/* What each CPU read back from its own registers during bring-up (TODO-33
 * section 4). Slot n is written once by CPU n before it announces READY (the
 * BSP's in Phase 1) and published by setting bit n of s_cpu_rb_valid with
 * release; readers acquire the bit first. */
static struct cpu_table_readback s_cpu_rb[MAX_CPUS];
static uint32_t s_cpu_rb_valid;

/* Last AP-path POST16 stage ap_entry reached on each CPU (boot_init.h
 * POST16_AP_*), so the BSP can name where an AP that never came up stopped.
 * The trampoline's own stages are in the AP data page (AP_POST_BASE). */
static uint16_t s_ap_stage[MAX_CPUS];

_Static_assert(MAX_CPUS <= 32, "s_cpu_rb_valid is a 32-bit mask");

/* AP stage marker: its low byte on port 0x80, the word in s_ap_stage. Raw
 * port I/O only, so it is safe on an AP before `sti`. */
static inline void ap_post16(uint32_t cpu, uint16_t code)
{
    __asm__ volatile("outb %0, $0x80" :: "a"((uint8_t)code));
    if (cpu < MAX_CPUS)
        __atomic_store_n(&s_ap_stage[cpu], code, __ATOMIC_RELEASE);
}

/* ---- AP envelope and bootstrap root (higher-half startup) ----
 *
 * The envelope is the one physical page APs start in (AP_TRAMPOLINE_ADDR: the
 * trampoline code, AP_DATA and the records). The loader claims it with
 * AllocateAddress and keeps it in the direct map (BOOT_CAP_AP_ENVELOPE); the
 * kernel reaches it ONLY through that alias, and only once smp_init has seen
 * the claim and the leaf. Without both, nothing touches the page and the boot
 * runs on the BSP alone.
 *
 * APs start on the bootstrap root: one root for the boot, built here below
 * 4 GiB (the trampoline loads CR3 in 32-bit mode), sharing the kernel root's
 * upper half and identity-mapping just the envelope page; ap_entry switches
 * to the kernel root, which has no identity mapping, before anything else. */
static volatile uint8_t *s_ap_env;    /* direct-map view of the envelope, or NULL */
static uintptr_t s_ap_boot_root;      /* bootstrap root, kept while APs may start, or 0 */
static uintptr_t s_kernel_root;       /* the root ap_entry loads first */

static volatile uint8_t *smp_envelope_view(const char **why)
{
    if (!(g_boot_info.caps_present & (uint64_t)BOOT_CAP_AP_ENVELOPE)) {
        *why = "the loader did not claim the AP trampoline page";
        return (volatile uint8_t *)0;
    }
    if (!vmm_hhdm_maps(AP_TRAMPOLINE_ADDR, VMM_PAGE_SIZE)) {
        *why = "the AP trampoline page has no direct-map leaf";
        return (volatile uint8_t *)0;
    }
    if (!vmm_page_writable((uintptr_t)mm_phys_to_hhdm(AP_TRAMPOLINE_ADDR))) {
        *why = "the AP trampoline page is mapped read-only";
        return (volatile uint8_t *)0;
    }
    return (volatile uint8_t *)mm_phys_to_hhdm(AP_TRAMPOLINE_ADDR);
}

volatile void *smp_ap_envelope(void)
{
    return (volatile void *)s_ap_env;
}

static const char *s_ap_disabled_why = (const char *)0;

const char *smp_ap_disabled_reason(void) { return s_ap_disabled_why; }

uintptr_t smp_ap_boot_root(void)
{
    return s_ap_boot_root;
}

/* PML4, PDPT, PD and PT, contiguous below 4 GiB. Upper half copied from the
 * kernel root, low half empty except the envelope's identity leaf. */
#define AP_BOOT_ROOT_PAGES 4u
static uintptr_t smp_build_boot_root(uintptr_t kernel_root)
{
    uintptr_t base = pmm_alloc_contiguous_in(0x100000ULL, 0x100000000ULL, AP_BOOT_ROOT_PAGES);
    const uint64_t *kpml4;
    uint64_t *t;
    uint32_t i;

    if (!base)
        return 0;
    t = (uint64_t *)mm_phys_to_hhdm(base);
    kpml4 = (const uint64_t *)mm_phys_to_hhdm(kernel_root);
    if (!t || !kpml4)
        return 0;
    for (i = 0; i < AP_BOOT_ROOT_PAGES * 512u; i++)
        t[i] = 0;
    for (i = 256; i < 512; i++)
        t[i] = kpml4[i];
    t[0]          = (base + 1u * VMM_PAGE_SIZE) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    t[512 + 0]    = (base + 2u * VMM_PAGE_SIZE) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    t[1024 + 0]   = (base + 3u * VMM_PAGE_SIZE) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    t[1536 + (AP_TRAMPOLINE_ADDR >> 12)] =
        (uint64_t)AP_TRAMPOLINE_ADDR | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    return base;
}

static int smp_addr_is_kernel_high(uint64_t a)
{
    return mm_virt_in_image(a) || mm_virt_in_hhdm(a);
}

void smp_cpu_table_readback(struct cpu_table_readback *out)
{
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } gdtr, idtr;
    uint16_t tr;
    const uint8_t *d;
    uint64_t rsp;

    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    __asm__ volatile("sidt %0" : "=m"(idtr));
    __asm__ volatile("str %0" : "=r"(tr));
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    {
        uint64_t root;
        __asm__ volatile("mov %%cr3, %0" : "=r"(root));
        out->cr3 = root & PTE_ADDR_MASK;
    }

    out->gdtr = gdtr.base;
    out->idtr = idtr.base;
    /* The TSS base is in the 16-byte system descriptor TR selects: bytes 2-4
     * and 7 hold base[31:0], bytes 8-11 hold base[63:32] (Intel SDM Vol. 3A,
     * 64-bit TSS descriptor). A null TR or one past the GDT limit reads as 0,
     * which the fault check names. */
    out->tss = 0;
    tr &= (uint16_t)~7u;
    if (tr && (uint32_t)tr + 15u <= (uint32_t)gdtr.limit) {
        d = (const uint8_t *)(uintptr_t)(gdtr.base + tr);
        out->tss = (uint64_t)d[2] | ((uint64_t)d[3] << 8) | ((uint64_t)d[4] << 16) |
                   ((uint64_t)d[7] << 24) | ((uint64_t)d[8] << 32) |
                   ((uint64_t)d[9] << 40) | ((uint64_t)d[10] << 48) |
                   ((uint64_t)d[11] << 56);
    }
    out->gs_base = msr_read(MSR_IA32_GS_BASE);
    out->rsp = rsp;
}

const char *smp_cpu_tables_fault(const struct cpu_table_readback *rb, uint32_t cpu)
{
    if (!rb || cpu >= MAX_CPUS)
        return "no readback";
    if (!mm_virt_in_image(rb->gdtr))
        return "GDT below the kernel image window";
    if (!mm_virt_in_image(rb->idtr))
        return "IDT below the kernel image window";
    if (!mm_virt_in_image(rb->tss))
        return "TSS below the kernel image window";
    if (rb->gs_base != (uint64_t)(uintptr_t)&cpu_data[cpu])
        return "GS_BASE is not this CPU's cpu_data slot";
    if (!smp_addr_is_kernel_high(rb->rsp))
        return "kernel stack below the upper half";
    /* An AP starts on the bootstrap root, which still maps the envelope low;
     * it must be on the kernel root before it signals READY (ap_entry). */
    if (cpu != 0 && s_kernel_root && rb->cr3 != (uint64_t)s_kernel_root)
        return "AP still on the bootstrap root";
    return (const char *)0;
}

static void smp_record_readback(uint32_t cpu, const struct cpu_table_readback *rb)
{
    s_cpu_rb[cpu] = *rb;
    __atomic_fetch_or(&s_cpu_rb_valid, 1u << cpu, __ATOMIC_RELEASE);
}

const struct cpu_table_readback *smp_cpu_recorded_readback(uint32_t cpu)
{
    if (cpu >= MAX_CPUS || !(__atomic_load_n(&s_cpu_rb_valid, __ATOMIC_ACQUIRE) & (1u << cpu)))
        return (const struct cpu_table_readback *)0;
    return &s_cpu_rb[cpu];
}

void smp_bsp_check_tables_high(void)
{
    struct cpu_table_readback rb;
    const char *why;

    smp_cpu_table_readback(&rb);
    smp_record_readback(0, &rb);
    why = smp_cpu_tables_fault(&rb, 0);
    if (why) {
        klog(LOG_FATAL, "smp",
             "CPU 0: %s (GDT %p IDT %p TSS %p GS_BASE %p RSP %p)", why,
             (void *)rb.gdtr, (void *)rb.idtr, (void *)rb.tss,
             (void *)rb.gs_base, (void *)rb.rsp);
        boot_halt("CPU 0 runs on a descriptor table, stack or GS_BASE below the higher half");
    }
#ifdef KERNEL_TESTS
    /* For the smoke test to read, as the AP line in smp_init. */
    klog(LOG_INFO, "smp", "CPU 0 high: RSP %p GS_BASE %p IST %p (GDT %p IDT %p TSS %p)",
         (void *)rb.rsp, (void *)rb.gs_base, (void *)gdt_get_cpu_ist(0, 1),
         (void *)rb.gdtr, (void *)rb.idtr, (void *)rb.tss);
#endif
}

/* Live online set (TODO-10 S21). Bit N = logical CPU N is online NOW. This is
 * both the SOLE active-membership API and the PUBLICATION POINT: the BSP's
 * per-AP bringup waits, the live count, and every consumer asking "which CPUs
 * are active" read this word, so a parked CPU disappears from the system's
 * view of itself the moment it parks. per_cpu_data.is_online remains the AP's
 * own per-CPU flag and is written earlier in the same sequence.
 *
 * The two words cannot disagree in the dangerous direction: publish sets
 * is_online BEFORE the mask bit and retract clears the mask bit BEFORE
 * is_online, so the mask is always a SUBSET of the true online set. An
 * interleaving can under-report a CPU that is coming up; none can report a
 * parked CPU as active. smp_init verifies that subset relation once, at the
 * end of bringup, where the online set is fixed. */
static uint32_t            online_mask = 0;

/* CPU slots bringup DISCOVERED (1 + APs enumerated from the MADT). Fixed once
 * smp_init() returns; this is the machine's configuration, not its live state.
 * Kept separate from the online mask because a consumer asking "how big is
 * this machine" and one asking "how many CPUs can run work" got the same
 * answer before this section, and that answer was wrong for one of them. */
static uint32_t            present_cpus = 0;

_Static_assert(MAX_CPUS <= SMP_ONLINE_MASK_BITS,
    "online_mask is a uint32_t -- one bit per logical CPU slot");

#ifdef KERNEL_TESTS
/* Degraded-configuration injections (forced abandonment and late start), each a
 * slot number, 0 = off (slot 0 is the BSP). Written once on the BSP at the top
 * of smp_init(), before any SIPI, whose delivery orders them for an AP.
 *   test_abandon_ap: the AP claims its record and holds there, stackless, in
 *     the trampoline (AP_OFF_HOLD): the BSP times out, loses the revoke (the
 *     claim stands) and abandons it through the normal arbitration, keeping
 *     its stack and TSS. Then the hold is released, and the AP must come up
 *     on them and park unpublished.
 *   test_late_ap: the BSP sends no SIPI in the slot's window, so it wins the
 *     revoke and releases the stack and TSS; then it starts the AP anyway and
 *     proves the late AP could not claim the revoked record. */
static uint32_t            s_inject_abandon_ap = 0;
static uint32_t            s_inject_late_ap = 0;
#endif

/* 1 when AP slot `cpu` has announced READY -- the signal the BSP's bringup wait
 * keys off since TODO-10 S27, replacing the AP's own membership publication. */
static int ap_bringup_is_ready(uint32_t cpu)
{
    if (cpu >= MAX_CPUS)
        return 0;
    return __atomic_load_n(&cpu_data[cpu].ap_bringup_state, __ATOMIC_ACQUIRE)
           == AP_BRINGUP_READY;
}

/* ---- MSR helpers ---- */

/* wrmsr/rdmsr/MSR_GS_BASE now provided by kernel/msr.h
 * (MSR_IA32_GS_BASE = 0xC0000101) */

/* Read CR3 (BSP's page table base) */
static inline uint64_t read_cr3(void)
{
    uint64_t val;
    __asm__ volatile("mov %%cr3, %0" : "=r"(val));
    return val;
}

/* ---- Early BSP per-CPU init ---- */

void smp_early_bsp_init(void)
{
    /* Minimal init so smp_this_cpu() works before smp_init().
     * The timer ISR uses smp_this_cpu() for IRQL tracking.
     * On bare metal, GS_BASE defaults to 0 and gs:0 reads IVT
     * garbage instead of NULL -- crashing the IRQL code. */
    cpu_data[0].self          = &cpu_data[0];
    cpu_data[0].cpu_id        = 0;
    /* BEFORE anything that could fault. The panic park path resolves its slot
     * through this field and nothing else, so a BSP that faulted between here
     * and a later publish point would be unable to find its own block. */
    smp_publish_panic_safe_id(&cpu_data[0]);
    /* Publishes is_online, the claim word (IDLE) and online-mask bit 0 in one
     * place, so smp_cpu_count() reports the BSP from Phase 0 onward rather
     * than depending on smp_init() having run. */
    (void)smp_publish_cpu_online(&cpu_data[0]);
    irql_store(&cpu_data[0], PASSIVE_LEVEL);
    cpu_data[0].current_task  = (void *)0;
    cpu_data[0].irq_count     = 0;
    cpu_data[0].preempt_count = 0;

    /* KPTI: Initialize CR3 pair. kernel_cr3 = current boot PML4.
     * user_cr3 = kernel_cr3 (no isolation until allocates sparse PML4). */
    {
        uint64_t cr3_val;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_val));
        cpu_data[0].kernel_cr3 = cr3_val;
        cpu_data[0].user_cr3   = cr3_val; /* no isolation yet */
    }

    msr_write(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)&cpu_data[0]);

    /* Runtime verify: read gs:0 back via inline asm and confirm it
     * matches the address we just wrote. If GS_BASE is wrong, every
     * per-CPU access in the kernel will read garbage. */
    {
        struct per_cpu_data *readback;
        __asm__ volatile("mov %%gs:0, %0" : "=r"(readback));
        if (readback != &cpu_data[0]) {
            /* Port 0x80 only. This runs before Phase 0 adopts the handoff's
             * UART (so COM1 may be an excluded device), and serial_write()
             * takes a lock path that relies on the per-CPU state whose
             * verification just failed. */
            __asm__ volatile("outb %0, $0x80" :: "a"((uint8_t)POSTCODE_BSP_GS_BAD));
            for (;;) __asm__ volatile("cli; hlt");
        }
    }

    /* fast-path transition ring: initialize BSP ring now that
     * gs:0 is valid. transition_ring_record is a no-op until the
     * init marker is set, so any pre-init ring-3 transition is
     * safely dropped rather than crashing. */
    {
        extern void transition_ring_init_this_cpu(void);
        transition_ring_init_this_cpu();
    }
}

/* ---- Delay helpers ---- */

uint64_t smp_us_to_tsc(uint32_t us, uint64_t tsc_hz)
{
    /* Split so neither product can overflow for any 32-bit `us` and any rate
     * below 2^44 Hz; rounded UP so a delay is never shorter than asked. */
    uint64_t whole = (tsc_hz / 1000000u) * (uint64_t)us;
    uint64_t frac  = ((tsc_hz % 1000000u) * (uint64_t)us + 999999u) / 1000000u;
    return whole + frac;
}

uint64_t smp_pick_tsc_hz(uint64_t mono_hz, uint64_t loader_hz)
{
    const uint64_t hz[2] = { mono_hz, loader_hz };
    uint32_t i;

    for (i = 0; i < 2u; i++)
        if (hz[i] >= MONO_TSC_HZ_MIN && hz[i] <= MONO_TSC_HZ_MAX)
            return hz[i];
    return 0;
}

uint64_t smp_tick_rate(uint64_t cycles, uint32_t tick_hz)
{
    uint64_t hz = cycles / (SMP_TICK_SPAN - 1u);

    hz += hz / 1000u + 1u;

    if (tick_hz == 0 || hz > MONO_TSC_HZ_MAX / tick_hz)
        return MONO_TSC_HZ_MAX;
    hz *= tick_hz;
    /* Slower than any TSC: it stood still for a while, so this is no rate. */
    return hz < MONO_TSC_HZ_MIN ? MONO_TSC_HZ_MAX : hz;
}

uint64_t smp_measure_tick_rate(uint64_t (*now)(void), uint64_t budget)
{
    uint64_t first = now();
    smp_wait_t w = { now, first, budget, first, 0, SMP_TICK_STILL };
    uint32_t i;

    for (i = 0; i <= SMP_TICK_SPAN; i++) {
        uint64_t n = system_get_ticks();

        while (system_get_ticks() == n) {
            if (smp_wait_over(&w))
                return MONO_TSC_HZ_MAX;
            __asm__ volatile("pause");
        }
        if (i == 0)
            first = now();
    }
    return smp_tick_rate(now() - first, system_get_freq());
}

/* Measured by smp_init() against the running tick, only when nothing else
 * knows the rate; written before any AP runs. It times the waits that give up
 * on another CPU, not clocks and not the delays the startup protocol demands. */
static uint64_t s_tick_tsc_hz;

static uint64_t smp_tsc_hz(void)
{
    uint64_t hz;

    /* Refused for this boot: the rate measured against the tick is no way back. */
    if (mono_clock_source_stopped(MONO_SRC_TSC))
        return 0;
    hz = smp_pick_tsc_hz(mono_tsc_hz(), boot_timing_tsc_freq());
    return hz ? hz : s_tick_tsc_hz;
}

uint64_t smp_ticks(uint32_t us)
{
    return smp_us_to_tsc(us, smp_tsc_hz());
}

#ifdef KERNEL_TESTS
static uint32_t s_test_still_cpu;       /* CPU + 1 */
static uint32_t s_test_still_looks;

static uint32_t s_test_still_reads;

uint32_t smp_wait_test_reads(void)
{
    return __atomic_load_n(&s_test_still_reads, __ATOMIC_RELAXED);
}

static uint64_t smp_test_still_tsc(void)
{
    __atomic_fetch_add(&s_test_still_reads, 1u, __ATOMIC_RELAXED);
    return 1u;
}

uint64_t smp_test_set_tick_rate(uint64_t hz)
{
    uint64_t was = s_tick_tsc_hz;

    s_tick_tsc_hz = hz;
    return was;
}

void smp_wait_test_freeze(uint32_t cpu, uint32_t looks)
{
    s_test_still_looks = looks;
    __atomic_store_n(&s_test_still_cpu, looks ? cpu + 1u : 0u, __ATOMIC_RELEASE);
}
#endif

/* The counter of a wait that has no rate: it reads the TSC, so that a look
 * costs what it does with one, and shows no progress whatever that does. */
static uint64_t smp_uncounted_tsc(void)
{
    (void)mono_tsc_raw();
    return 0;
}

void smp_wait_set(smp_wait_t *w, uint32_t us, uint64_t tsc_hz)
{
    /* No rate: the clock refused the TSC after the start, or nothing measured
     * it. A budget of 0 cycles would be over at the first look. */
    w->now = tsc_hz ? mono_tsc_raw : smp_uncounted_tsc;
    w->budget = tsc_hz ? smp_us_to_tsc(us, tsc_hz) : ~0ull;
    w->still = 0;
    w->still_max = (uint64_t)us * SMP_WAIT_STILL_PER_US;
    w->start = w->last = w->now();
}

void smp_wait_begin(smp_wait_t *w, uint32_t us)
{
    smp_wait_set(w, us, smp_tsc_hz());
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_test_still_cpu, __ATOMIC_ACQUIRE) == smp_cpu_id() + 1u) {
        w->now = smp_test_still_tsc;
        w->still_max = s_test_still_looks;
        w->start = w->last = w->now();
    }
#endif
}

int smp_wait_over(smp_wait_t *w)
{
    uint64_t now;
    int64_t elapsed;

    if (w->still >= w->still_max)       /* given up already: a counter that runs again reopens nothing */
        return 1;
    now = w->now();
    /* A signed difference: neither a wrap nor a step back ends the wait early. */
    elapsed = (int64_t)(now - w->start);
    if (elapsed >= 0 && (uint64_t)elapsed >= w->budget) {
        w->still = w->still_max;
        return 1;
    }
    /* Only a counter that gets further is running: one that jumps between two
     * values changes at every look and would never end the wait. */
    if (elapsed > (int64_t)(w->last - w->start)) {
        w->last = now;
        w->still = 0;
        return 0;
    }
    return ++w->still >= w->still_max;
}

uint64_t smp_min_ticks(uint32_t us, uint64_t known_hz)
{
    return smp_us_to_tsc(us, known_hz ? known_hz : MONO_TSC_HZ_MAX);
}

uint64_t smp_delay_hz(uint64_t mono_hz, uint64_t loader_hz, int invariant)
{
    return invariant ? smp_pick_tsc_hz(mono_hz, loader_hz) : 0u;
}

/* Busy-wait at least `us` microseconds. The INIT settle and the post-SIPI wait
 * are minimums from the MP startup protocol, so a counter has to show that the
 * time passed. Where none can, the raw TSC waits at the clock's or the loader's
 * rate, or with neither, or a rate that may change, at one it cannot exceed; never at the rate measured
 * against the tick. Interrupts may be masked. */
static void smp_delay_us(uint32_t us)
{
    smp_wait_t w;

    if (timer_stall_us(us) == 0)
        return;
    smp_wait_begin(&w, us);
    w.budget = smp_min_ticks(us, smp_delay_hz(mono_tsc_hz(), boot_timing_tsc_freq(),
                                              cpu_has(CPU_FEATURE_TSC_INV)));
    while (!smp_wait_over(&w))
        __asm__ volatile("pause");
}

/* The pause between two looks at what another CPU has to do: no minimum, so the
 * raw TSC times it and no counter is tried first. */
static void smp_poll_pause(void)
{
    smp_wait_t w;

    smp_wait_begin(&w, 1000u);
    while (!smp_wait_over(&w))
        __asm__ volatile("pause");
}

/* Record the BSP's task register (loaded by gdt_init) and report a mismatch.
 * Runs on every smp_init path, the uniprocessor one included. */
static void smp_record_bsp_tr(void)
{
    uint16_t tr;

    __asm__ volatile("str %0" : "=r"(tr));
    cpu_data[0].tr_selector = tr;
    if (tr != gdt_tss_selector(0))
        klog(LOG_ERROR, "smp", "BSP loaded TR 0x%x, expected 0x%x",
             (uint64_t)tr, (uint64_t)gdt_tss_selector(0));
}

/* ---- Bringup records (TODO-09-boot S10) ---- */

int ap_rec_revoke(struct ap_rec *rec)
{
    uint32_t expected = AP_REC_ARMED;

    if (!rec)
        return 0;
    return __atomic_compare_exchange_n(&rec->state, &expected, AP_REC_REVOKED, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
}

int ap_rec_prepare(struct ap_rec *rec, uint32_t apic_id, uint64_t stack)
{
    if (!rec || stack == 0 || __atomic_load_n(&rec->state, __ATOMIC_ACQUIRE) != AP_REC_EMPTY)
        return -1;
    rec->apic_id = apic_id;
    rec->stack = stack;
    __atomic_store_n(&rec->state, AP_REC_PREPARED, __ATOMIC_RELEASE);
    return 0;
}

int ap_rec_apic_in_use(const struct ap_rec *table, uint32_t n, uint32_t apic_id)
{
    uint32_t i;

    if (!table)
        return 0;
    for (i = 0; i < n; i++)
        if (__atomic_load_n(&table[i].state, __ATOMIC_ACQUIRE) != AP_REC_EMPTY &&
            table[i].apic_id == apic_id)
            return 1;
    return 0;
}

#define AP_STACK_PAGES (AP_STACK_SIZE / 4096u)

/* Return a guarded AP stack (its lowest usable byte). Non-zero when it is not
 * back in the PMM yet (kstack_free retries it). */
static int ap_stack_release(uintptr_t stack_lo)
{
    return kstack_free(stack_lo, AP_STACK_PAGES);
}

/* ---- AP entry point (called from trampoline in 64-bit mode) ---- */

void ap_entry(uint32_t cpu_index)
{
    struct per_cpu_data *pcpu;

    /* Off the bootstrap root first: from here on this CPU runs on the kernel
     * root, which carries no envelope leaf (higher-half startup). The trampoline
     * is done with the envelope; everything below is high. */
    __asm__ volatile("mov %0, %%cr3" :: "r"((uint64_t)s_kernel_root) : "memory");

    /* Set up GS base to point to this CPU's per_cpu_data */
    pcpu = &cpu_data[cpu_index];
    pcpu->self   = pcpu;        /* self-pointer for gs:0 access */
    pcpu->cpu_id = cpu_index;   /* set BEFORE ap_cpu_harden: cpu_validate_ap_
                                 * features + the CR-pin BSP/AP fault routing
                                 * (cpu_id==0 means BSP) read smp_this_cpu()->
                                 * cpu_id; a late set left it 0 and made an AP
                                 * look like the BSP. */

    /* KPTI: AP gets same kernel CR3 as BSP (shared boot PML4).
     * user_cr3 = kernel_cr3 until allocates per-process PML4. */
    {
        uint64_t cr3_val;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_val));
        pcpu->kernel_cr3 = cr3_val;
        pcpu->user_cr3   = cr3_val;
    }

    msr_write(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)pcpu);
    ap_post16(cpu_index, POST16_AP_ENTRY);

    /* The trampoline loaded this CPU's TSS (ltr) from its record index. Read
     * it back so the BSP can confirm every AP runs on its own TSS. */
    {
        uint16_t tr;
        __asm__ volatile("str %0" : "=r"(tr));
        pcpu->tr_selector = tr;
    }

    /* CPU security hardening on this AP: match the BSP XCR0, enable the
     * gated NX/UMIP/PKU/SMEP/SMAP set, replay the BSP MSR profile (PAT,
     * TSC_AUX), and verify against the BSP baseline (warn-only on drift;
     * force-after-validation of any missing CR4 bit is the feature
     * consistency validation's job, not this path). Page tables already
     * have U/S cleared by the BSP's vmm_apply_nx_policy(), so SMEP/SMAP are
     * safe here. Replaces the former bare cpu_harden() +
     * cpu_harden_post_pagetable() + ad-hoc TSC_AUX write. */
    ap_cpu_harden(cpu_index);

    /* Program SYSCALL/SYSRET MSRs (STAR/LSTAR/FMASK/EFER.SCE) quietly on this
     * AP so ring-3 tasks scheduled on any CPU see identical fast-syscall state.
     * Zero klog here because IRQs are masked. If readback verification fails,
     * park dark before READY/online publication so the BSP bringup wait
     * abandons this slot cleanly rather than publishing a broken CPU online. */
    {
        extern int syscall_init_fast_ap(void);
        pcpu->syscall_fast_ok = (uint8_t)syscall_init_fast_ap();
        if (!pcpu->syscall_fast_ok) {
            for (;;)
                __asm__ volatile("cli; hlt");
        }
    }

    /* Initialize this AP's LAPIC */
    lapic_init_ap();

    /* Identity guard (TODO-09-boot S10), now a SECOND net. cpu_index is the
     * index of the bringup record this AP claimed in the trampoline, and it
     * could only claim the record carrying its own live APIC ID (struct ap_rec,
     * smp.h), so a slow AP can no longer arrive under another slot's index or
     * on another AP's stack. The check stays because it is cheap and it also
     * catches a trampoline-side identity read that disagrees with the LAPIC
     * driver's: a mismatch parks dark, never counted or scheduled. */
    {
        uint32_t live = lapic_id();
        if (live != pcpu->lapic_id) {
            for (;;)
                __asm__ volatile("cli; hlt");
        }
        pcpu->lapic_id = live;
    }
    /* Published immediately after the identity guard above accepted this slot,
     * and long before any async init step can be dispatched here -- the panic
     * park path has no other way to find this block without GS.
     *
     * A REFUSAL PARKS THIS AP, exactly as the live-LAPIC guard above parks an
     * impostor, and for a sharper reason than missing bookkeeping. If this CPU
     * carried on unpublished, a later lookup for its id would resolve to the
     * slot that DID publish it -- so a fault here would retract a LIVE CPU and
     * publish failure into ITS async fields while leaving this one online.
     * Parking dark costs one CPU on a platform that is already reporting
     * duplicate CPUID identities; continuing costs a running one. */
    if (!smp_publish_panic_safe_id(pcpu)) {
        for (;;)
            __asm__ volatile("cli; hlt");
    }
    /* PLACED AFTER THE GUARD, which is now cheap to honour: the record claim
     * in the trampoline already bound this cpu_index to this CPU's live APIC
     * ID, so the slot written here is this CPU's own (TODO-09-boot S10). */
    pcpu->irq_count  = 0;
    pcpu->preempt_count = 0;
    pcpu->isr_depth = 0;    /* this CPU starts in no interrupt: its raises write the TPR */
    irql_store(pcpu, PASSIVE_LEVEL);
    pcpu->current_task  = (void *)0;

    /* fast-path transition ring: initialize AP ring now that
     * gs points at this AP's per_cpu_data. Same idempotent no-op
     * rule as BSP init above. */
    {
        extern void transition_ring_init_this_cpu(void);
        transition_ring_init_this_cpu();
    }

    /* Memory barrier to ensure all writes are visible before incrementing count */
    smp_mb();

    /* Publish this AP as online as the LAST act before parking. The
     * ONLINE-MASK BIT is the single publication point the BSP uses to (a) end
     * its per-AP bringup wait, (b) derive the live CPU count, and (c) gate the
     * per-AP audit -- it is written last inside smp_publish_cpu_online, so
     * there is no partial publication a waiter can mistake for a complete one
     * (TODO-10 S21; before that section the waits keyed off is_online, which
     * lands earlier in the same sequence). An acquire-load that observes the
     * bit is guaranteed to see every preceding write (lapic_id, the
     * ap_cpu_harden() snapshot); an AP that never reached here has no bit, so
     * the BSP's waited / counted / audited sets are identical. The AP emits NO serial output from here to
     * `sti` (klog busy-waits on the UART with IRQs masked); the BSP emits the
     * "online" line + hardening audit from the buffered per_cpu_data after
     * bringup -- see smp_init. */
    /* Bringup handshake (TODO-09-boot S10, made terminal by TODO-10 S27):
     * announce READY and then WAIT for the BSP's verdict. This AP publishes
     * nothing of its own -- membership is the BSP's to grant, which is what
     * makes the live set final when smp_init() returns. Losing this CAS means
     * the BSP already abandoned us, so park dark. */
    /* Prove this CPU runs high before it offers itself (higher-half startup):
     * the readback is recorded either way, and a CPU on a low table, a low
     * stack or the wrong GS_BASE parks dark WITHOUT announcing READY, so it is
     * never published. The BSP names it and halts the boot (smp_init), where
     * logging is safe; this CPU emits nothing before `sti`. */
    {
        struct cpu_table_readback rb;

        smp_cpu_table_readback(&rb);
        smp_record_readback(cpu_index, &rb);
        if (smp_cpu_tables_fault(&rb, cpu_index)) {
            for (;;)
                __asm__ volatile("cli; hlt");
        }
        ap_post16(cpu_index, POST16_AP_TABLES_HIGH);
    }

    if (!smp_ap_bringup_ready(&pcpu->ap_bringup_state)) {
        ap_post16(cpu_index, POST16_AP_PARKED);
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    /* Await the verdict with interrupts still masked. The BSP resolves EVERY
     * discovered slot inside its bringup loop, so this wait terminates without
     * a deadline of its own: either it accepts us (membership already
     * published, then ONLINE) or it abandons us. An AP stalled arbitrarily long
     * before reaching READY is abandoned and never gets here at all; one
     * stalled HERE simply observes the verdict late and acts on it, which is
     * exactly the property the old protocol lacked -- there, a stall after the
     * AP's own ONLINE CAS made it live with the BSP unable to intervene. */
    {
        uint32_t verdict;
        do {
            __asm__ volatile("pause");
            verdict = __atomic_load_n(&pcpu->ap_bringup_state, __ATOMIC_ACQUIRE);
        } while (verdict == AP_BRINGUP_READY);

        if (verdict != AP_BRINGUP_ONLINE) {
            /* Abandoned -- park dark, never online: no scheduler visibility and
             * no stray IPI handling for a CPU the BSP gave up on. */
            ap_post16(cpu_index, POST16_AP_PARKED);
            for (;;)
                __asm__ volatile("cli; hlt");
        }
    }

    /* Drop every translation this CPU cached during bringup. The BSP set this
     * CPU's online-mask bit before storing ONLINE, so any shootdown that read
     * the mask without the bit ran its page-table store before this flush:
     * nothing this CPU cached can outlive it (tlb.h). From here on, shootdowns
     * reach this CPU by IPI, served once interrupts are enabled below. */
    tlb_flush_local_all();

    /* Accepted. The BSP published this slot's membership BEFORE storing ONLINE,
     * so by the time the acquire-load above returned it, the async claim, the
     * is_online flag and the online-mask bit are all already visible -- there is
     * no window in which this CPU is live but uncounted.
     *
     * AP is parked -- enable interrupts and halt. An IPI ends the HLT. DPCs run
     * here rather than in an IPI handler because this is the one place on an AP
     * that is known to be below DISPATCH_LEVEL with interrupts on, so a callback
     * can neither nest on an interrupted one nor run with IF clear. */
    __asm__ volatile("sti");
    for (;;) {
        if (!dpc_idle_dispatch())
            pm_idle_c1();   /* same STI;HLT, plus per-CPU idle accounting. A wake
                             * landing between the check above and the halt is
                             * retried by the BSP tick while the queue is
                             * non-empty, so it costs one tick and never strands. */
    }
}

static void smp_wake_ipi_init(void);

/* ---- SMP initialization (BSP side) ---- */

/* The processors the MADT reports enabled, the BSP included, as many as fit a
 * slot: the present count when AP bringup is disabled (smp.h: present is the
 * discovery snapshot; it never falls, and it is not a count of what ran). */
static uint32_t smp_madt_present_count(void)
{
    uint32_t n = 0, i, cpus = acpi_get_cpu_count();

    for (i = 0; i < cpus && n < MAX_CPUS; i++) {
        const struct cpu_info *ci = acpi_get_cpu_info(i);
        if (ci && ci->enabled)
            n++;
    }
    return n ? n : 1u;
}

/* Everything the boot needs when no AP will run: the BSP-only half of
 * smp_init()'s finalization. Every path that decides against AP bringup ends
 * here, the uniprocessor machine and each refusal before the first SIPI
 * alike, so none of them skips the feature mask, the audit, the rendezvous
 * vector or the present count. The BSP's own per-CPU block and online bit
 * are set up by the caller. */
/* No AP starts on this boot: say why and drop what bringup prepared. Only
 * before the first SIPI, when no AP can be using any of it. Never LOG_FATAL:
 * that halts, and the BSP alone is a working machine. */
static void smp_disable_aps(const char *why)
{
    s_ap_disabled_why = why;
    s_ap_env = (volatile uint8_t *)0;
    if (s_ap_boot_root)
        pmm_free_contiguous(s_ap_boot_root, AP_BOOT_ROOT_PAGES);
    s_ap_boot_root = 0;
    klog(LOG_WARN, "smp", "AP bringup disabled: %s -- running on the BSP alone", why);
}

static void smp_finish_bsp_only(void)
{
    /* Present is what the machine has, not what started: with AP bringup
     * disabled the MADT's processors still exist (MaximumProcessors and
     * the configuration stamp read it); only the BSP is online. */
    __atomic_store_n(&present_cpus, smp_madt_present_count(), __ATOMIC_RELEASE);
    /* No APs to validate; the global feature intersection is just the BSP's
     * probed feature set (TODO-09-boot S6). Publish it so consumers and the
     * cpu_feature_global_mask() query are valid on single-CPU systems. */
    cpu_features_finalize_global();
    /* Register audit trail (TODO-09-boot S9) runs on EVERY platform: capture
     * + emit the BSP's [CPU0 AUDIT] line and the (trivially consistent)
     * verdict here, since this path returns before the SMP audit below. */
    cpu_audit_registers(0);
    cpu_audit_log(0);
    cpu_audit_consistency_check(smp_cpu_count());
    smp_record_bsp_tr();
    /* Arm the barrier here too (TODO-26 S26). This path RETURNS before the
     * SMP registration below, so without this a uniprocessor machine would
     * leave s_rendezvous_ipi_ready clear and smp_rendezvous_begin() would
     * refuse every caller -- on the one configuration whose round is
     * trivially satisfiable, since it has no targets to signal. The
     * uniprocessor case is a real case, not a degenerate one: it is the
     * path an ACPI sleep transition takes on a single-core machine. */
    smp_rendezvous_ipi_init();
    /* The same summary the multi-CPU path ends with, so every boot states
     * its live set and a harness can hold any machine to its CPU count. */
    klog(LOG_INFO, "smp", "%u of %u CPUs online (BSP + %u APs)",
         (uint64_t)smp_cpu_count(), (uint64_t)smp_cpu_present_count(), 0ULL);
}

/* Every IPI of one startup pass (INIT, or either SIPI) is delivered within
 * this long, or the local APIC is taken to be stuck and no more are sent. */
#define AP_IPI_PASS_US 10000u

/* Resolve AP slot `ap` for good: online when it announced READY, abandoned when
 * it did not. The BSP's bringup loop calls it once per slot, as soon as the AP
 * is ready or when its response window closes. An AP that did not start is
 * reported by the bringup summary, not here: a line of serial output takes
 * tens of milliseconds, out of another AP's window. Nor is memory given back
 * here: `*revoked` gains the bit of a slot that never started, for the caller
 * to release after the last verdict. */
static void smp_resolve_ap(struct ap_rec *recs, uint32_t ap, uint32_t *revoked)
{
    /* Close the claim window. Winning the revoke means the AP never
     * claimed its record and now never can: whenever it wakes it finds no
     * ARMED record for its ID and parks before touching a stack. Losing it
     * means the AP claimed and is running on its OWN record, so the
     * verdict below (ready or abandoned) is safe either way. */
    if (ap_rec_revoke(&recs[ap])) {
        __atomic_store_n(&cpu_data[ap].ap_bringup_state,
                         AP_BRINGUP_ABANDONED, __ATOMIC_RELEASE);
        *revoked |= 1u << ap;
        return;
    }


    /* TERMINAL VERDICT (TODO-10 S27). Exactly one of {BSP-ABANDONED,
     * BSP-ONLINE} is reached for this slot, here, before the loop moves on
     * -- so no slot is left in a state a later AP write could change.
     * Publication order is load-bearing: membership FIRST, then the ONLINE
     * store that releases the AP. Reversed, the AP could sti and start
     * taking IPIs before its own mask bit existed, which is the
     * live-but-uncounted state this protocol exists to eliminate. */
    if (smp_bsp_bringup_arbitrate(&cpu_data[ap].ap_bringup_state)) {
        /* Accept the AP only if it actually became a member. Publication
         * can refuse (a slot past MAX_CPUS, or an open stop-the-world
         * round), and accepting past a refusal would release the AP into
         * normal operation carrying no mask bit -- live but uncounted,
         * which is the state the publication order exists to prevent. */
        if (smp_publish_cpu_online(&cpu_data[ap]) == 0) {
            smp_ap_bringup_accept(&cpu_data[ap].ap_bringup_state);
        } else {
            klog(LOG_ERROR, "smp",
                 "AP %u abandoned: online publication refused",
                 (uint64_t)ap);
            __atomic_store_n(&cpu_data[ap].ap_bringup_state,
                             AP_BRINGUP_ABANDONED, __ATOMIC_RELEASE);
        }
    }
}

#ifdef KERNEL_TESTS
/* The injected AP runs now, after every slot has its verdict. */
static void smp_run_injected_ap(struct ap_rec *recs, uint32_t ap_count, int inited)
{
    uint32_t ap = s_inject_late_ap, ms;
    smp_wait_t ipi;

    /* The late start the revoke exists for: the AP runs now, finds no ARMED
     * record for its ID and parks before it loads a stack. Its own refusal
     * count is the evidence that it ran; its record must still read REVOKED,
     * since TAKEN would mean it claimed (and ran on) the stack just released. */
    if (ap != 0 && ap <= ap_count && inited) {
        uint32_t *refused = (uint32_t *)(s_ap_env + (AP_REFUSED_BASE - AP_TRAMPOLINE_ADDR));
        uint32_t before = __atomic_load_n(refused, __ATOMIC_ACQUIRE);
        uint32_t st;

        smp_wait_begin(&ipi, AP_IPI_PASS_US);
        ms = lapic_send_sipi((uint8_t)cpu_data[ap].lapic_id, AP_TRAMPOLINE_ADDR >> 12, &ipi) == 0 ? 0u : 200u;
        for (; ms < 200 && __atomic_load_n(refused, __ATOMIC_ACQUIRE) == before; ms++)
            smp_poll_pause();
        st = __atomic_load_n(&recs[ap].state, __ATOMIC_ACQUIRE);
        if (st == AP_REC_REVOKED && ms < 200)
            klog(LOG_INFO, "smp",
                 "AP %u started after its claim was revoked: claim refused, record still revoked",
                 (uint64_t)ap);
        else
            klog(LOG_ERROR, "smp",
                 "AP %u started after its claim was revoked: record state %u, AP refusal %s",
                 (uint64_t)ap, (uint64_t)st, ms < 200 ? "seen" : "not seen");
    }

    /* Abandoned while it held at its claim: let it run now. It must come up on
     * the stack and TSS it keeps and find itself refused; its stage, reported
     * by the summary, is its own evidence. */
    ap = s_inject_abandon_ap;
    if (ap != 0 && ap <= ap_count && __atomic_load_n(&recs[ap].state, __ATOMIC_ACQUIRE) == AP_REC_TAKEN) {
        __atomic_store_n((uint32_t *)(s_ap_env + (AP_HOLD_BASE - AP_TRAMPOLINE_ADDR)), 0u,
                         __ATOMIC_RELEASE);
        for (ms = 0; ms < 200 && __atomic_load_n(&s_ap_stage[ap], __ATOMIC_ACQUIRE)
                                     != POST16_AP_PARKED; ms++)
            smp_poll_pause();
    }
}
#endif

void smp_init(void)
{
    smp_wait_t ipi_wait;            /* one per pass of startup IPIs */
    uint64_t window_ticks;
    uint32_t polls = 0;             /* milliseconds waited for APs to answer */
    int ipi_rc = 0;                 /* -1: the local APIC stopped delivering */
    uint32_t revoked = 0;           /* AP slots that never started: their memory goes back */
    uint32_t release_failed = 0;    /* AP slots whose stack or IST release failed */
    uint32_t cpu_count;
    uint32_t bsp_index = 0;
    uint32_t ap_count;
    uint32_t i;
    uint8_t *trampoline_dest;
    uint32_t trampoline_size;
    uint8_t gdtr[10];
    uint8_t idtr[10];
    struct ap_rec *recs;

    /* Freeze the BSP's hardened register/MSR baseline now -- after all
     * Phase 0/1 xstate mutations (simd_enable_avx512 may have cleared AVX-512
     * XCR0 bits) and before any AP starts -- so each AP replicates the BSP's
     * final state, not a recomputed-from-CPUID approximation. Recorded on
     * every platform, including single-CPU, for the register audit trail. */
    cpu_record_bsp_profile();

    /* The shootdown handler is live before any AP can come online, so the
     * first stack guard installed with a remote CPU present already reaches
     * it (tlb.h). The uniprocessor path needs it too: the mask is the only
     * thing that says there is nobody to reach. */
    tlb_shootdown_init();

    /* Every bringup record EMPTY before anything else, on every path (the
     * uniprocessor one included, so readers of the table never see stale
     * bytes): the page may hold a previous boot's or the firmware's data, and
     * a stale ARMED record would be claimable. */
    {
        const char *why = (const char *)0;

        s_ap_env = smp_envelope_view(&why);
        if (s_ap_env) {
            volatile uint8_t *r = s_ap_env + (AP_REC_BASE - AP_TRAMPOLINE_ADDR);
            for (i = 0; i < AP_REC_COUNT * AP_REC_SIZE; i++)
                r[i] = 0;
        }
        /* The bootstrap root before anything commits to starting APs, so a
         * machine without four frames below 4 GiB takes the same BSP-only
         * path as one without an envelope. */
        s_kernel_root = (uintptr_t)(read_cr3() & PTE_ADDR_MASK);
        if (s_ap_env && acpi_get_cpu_count() > 1) {
            s_ap_boot_root = smp_build_boot_root(s_kernel_root);
            if (!s_ap_boot_root) {
                s_ap_env = (volatile uint8_t *)0;
                why = "no frames below 4 GiB for the AP bootstrap root";
            }
        }
        if (!s_ap_env && acpi_get_cpu_count() > 1)
            smp_disable_aps(why);
    }

#ifdef KERNEL_TESTS
    /* Read the injection target once, on the BSP, before any AP starts. */
    {
        int64_t v = boot_arg_resolved_ival("test_abandon_ap");
        s_inject_abandon_ap = (v > 0 && v < (int64_t)MAX_CPUS) ? (uint32_t)v : 0u;
        if (s_inject_abandon_ap)
            klog(LOG_WARN, "smp",
                 "test_abandon_ap=%u -- AP slot %u will hold after its claim past the bringup timeout",
                 (uint64_t)s_inject_abandon_ap, (uint64_t)s_inject_abandon_ap);
        v = boot_arg_resolved_ival("test_late_ap");
        s_inject_late_ap = (v > 0 && v < (int64_t)MAX_CPUS) ? (uint32_t)v : 0u;
        if (s_inject_late_ap)
            klog(LOG_WARN, "smp",
                 "test_late_ap=%u -- AP slot %u will be started only after its claim is revoked",
                 (uint64_t)s_inject_late_ap, (uint64_t)s_inject_late_ap);
    }
#endif

    cpu_count = acpi_get_cpu_count();
    /* A cross-CPU wait ends by time only with a rate. Interrupts are on and the
     * tick runs. A refused TSC gets none: those waits count their looks. */
    if (cpu_count > 1 && smp_tsc_hz() == 0 && !mono_clock_source_stopped(MONO_SRC_TSC)) {
        s_tick_tsc_hz = smp_measure_tick_rate(mono_tsc_raw, SMP_TICK_BUDGET);
        klog(LOG_INFO, "smp", "TSC rate measured against the tick: %u MHz at most, 1 ms is %u cycles",
             s_tick_tsc_hz / 1000000u, smp_ticks(1000));
        if (s_tick_tsc_hz == MONO_TSC_HZ_MAX)
            klog(LOG_WARN, "smp", "the timer tick stalled or the host paused -- waits are at their longest");
    }
    if (cpu_count <= 1 || !s_ap_env) {
        if (cpu_count <= 1)
            klog(LOG_INFO, "smp", "Single CPU -- skipping AP bringup");
        /* Initialize BSP per-CPU data (no LAPIC init needed on single-core) */
        cpu_data[0].self         = &cpu_data[0];
        cpu_data[0].cpu_id       = 0;
        cpu_data[0].lapic_id     = lapic_available() ? lapic_id() : 0;
        (void)smp_publish_cpu_online(&cpu_data[0]);
        cpu_data[0].irq_count    = 0;
        cpu_data[0].preempt_count = 0;
        irql_store(&cpu_data[0], PASSIVE_LEVEL);
        cpu_data[0].current_task  = (void *)0;
        msr_write(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)&cpu_data[0]);
        smp_finish_bsp_only();
        return;
    }

    /* Initialize BSP per-CPU data first */
    cpu_data[0].self         = &cpu_data[0];
    cpu_data[0].cpu_id       = 0;
    cpu_data[0].lapic_id     = lapic_id();
    (void)smp_publish_cpu_online(&cpu_data[0]);
    cpu_data[0].irq_count    = 0;
    cpu_data[0].preempt_count = 0;
    irql_store(&cpu_data[0], PASSIVE_LEVEL);
    cpu_data[0].current_task  = (void *)0;
    msr_write(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)&cpu_data[0]);

    /* Find which MADT entry is the BSP */
    for (i = 0; i < cpu_count; i++) {
        const struct cpu_info *ci = acpi_get_cpu_info(i);
        if (ci && ci->is_bsp) {
            bsp_index = i;
            break;
        }
    }

    /* Copy AP trampoline code to physical 0x8000 */
    trampoline_dest = (uint8_t *)s_ap_env;
    trampoline_size = (uint32_t)(ap_trampoline_end - ap_trampoline_start);

    /* The code must end below the shared data it reads: a longer trampoline
     * would be overwritten by AP_DATA (and the records) below. */
    if (trampoline_size > (uint32_t)(AP_DATA_BASE - AP_TRAMPOLINE_ADDR)) {
        smp_disable_aps("the AP trampoline overlaps its data area");
        smp_finish_bsp_only();
        return;
    }
    for (i = 0; i < trampoline_size; i++)
        trampoline_dest[i] = ap_trampoline_start[i];


    klog(LOG_INFO, "smp",
         "Trampoline: %u bytes copied to 0x%x",
         (uint64_t)trampoline_size, (uint64_t)AP_TRAMPOLINE_ADDR);

    /* Get BSP's CR3, GDT, and IDT for AP use */
    gdt_get_gdtr(gdtr);
    idt_get_idtr(idtr);

    /* Write shared data that's constant across all APs */
    {
        volatile uint8_t *data = s_ap_env + (AP_DATA_BASE - AP_TRAMPOLINE_ADDR);
        uint32_t j;

        /* CR3 */
        /* The bootstrap root, not the kernel root: the trampoline enables
         * paging while running from the envelope's identity address. */
        *(volatile uint64_t *)(data + AP_OFF_CR3) = (uint64_t)s_ap_boot_root;

        /* GDT pointer (10 bytes) */
        for (j = 0; j < 10; j++)
            data[AP_OFF_GDT_PTR + j] = gdtr[j];

        /* IDT pointer (10 bytes) */
        for (j = 0; j < 10; j++)
            data[AP_OFF_IDT_PTR + j] = idtr[j];

        /* C entry point */
        *(volatile uint64_t *)(data + AP_OFF_ENTRY) =
            (uint64_t)(uintptr_t)ap_entry;

        /* Per-CPU block base and stride: the trampoline points GS_BASE at
         * its own block before it loads the kernel IDT, so a fault in the
         * AP's first instructions already finds a valid gs:0. */
        *(volatile uint64_t *)(data + AP_OFF_PERCPU) = (uint64_t)(uintptr_t)&cpu_data[0];
        *(volatile uint32_t *)(data + AP_OFF_PCPU_STRIDE) = (uint32_t)sizeof(struct per_cpu_data);

        /* Canary at offset 0x38 (unused by trampoline) */
        *(volatile uint32_t *)(data + AP_OFF_CANARY) = AP_CANARY_MAGIC;
    }

    /* Runtime verify: read back CR3 and entry point from the data area.
     * If the values don't match what we wrote, the trampoline page was
     * stomped (VBox AP parking firmware, DMA, etc.) or offsets are wrong. */
    {
        volatile uint8_t *data = s_ap_env + (AP_DATA_BASE - AP_TRAMPOLINE_ADDR);
        uint64_t rb_cr3   = *(volatile uint64_t *)(data + AP_OFF_CR3);
        uint64_t rb_entry = *(volatile uint64_t *)(data + AP_OFF_ENTRY);
        uint32_t rb_canary = *(volatile uint32_t *)(data + AP_OFF_CANARY);
        uint64_t rb_percpu = *(volatile uint64_t *)(data + AP_OFF_PERCPU);
        uint32_t rb_stride = *(volatile uint32_t *)(data + AP_OFF_PCPU_STRIDE);

        if (rb_percpu != (uint64_t)(uintptr_t)&cpu_data[0] ||
            rb_stride != (uint32_t)sizeof(struct per_cpu_data)) {
            smp_disable_aps("the AP trampoline page did not read back as written");
            smp_finish_bsp_only();
            return;
        }

        if (rb_cr3 != (uint64_t)s_ap_boot_root) {
            smp_disable_aps("the AP trampoline page did not read back as written");
            smp_finish_bsp_only();
            return;
        }
        if (rb_entry != (uint64_t)(uintptr_t)ap_entry) {
            smp_disable_aps("the AP trampoline page did not read back as written");
            smp_finish_bsp_only();
            return;
        }
        if (rb_canary != AP_CANARY_MAGIC) {
            smp_disable_aps("the AP trampoline page did not read back as written");
            smp_finish_bsp_only();
            return;
        }
    }

    /* ---- Pass 1: prepare every startable AP (TODO-09-boot S10) ----
     * Each AP gets its logical slot, a guarded kernel stack, its own TSS with
     * guarded IST stacks, and a bringup record naming its APIC ID. Nothing is
     * armed yet, so no AP can claim anything; an AP that cannot be fully
     * prepared is never sent INIT at all. Records are written once and never
     * reused (struct ap_rec in smp.h). */
    recs = (struct ap_rec *)(uintptr_t)(s_ap_env + (AP_REC_BASE - AP_TRAMPOLINE_ADDR));
    {
        volatile uint16_t *post = (volatile uint16_t *)(s_ap_env + (AP_POST_BASE - AP_TRAMPOLINE_ADDR));
        uint32_t j;

        for (j = 0; j < AP_REC_COUNT; j++)
            post[j] = 0;
        *(volatile uint32_t *)(s_ap_env + (AP_REFUSED_BASE - AP_TRAMPOLINE_ADDR)) = 0;
        *(volatile uint32_t *)(s_ap_env + (AP_HOLD_BASE - AP_TRAMPOLINE_ADDR)) = 0;
#ifdef KERNEL_TESTS
        *(volatile uint32_t *)(s_ap_env + (AP_HOLD_BASE - AP_TRAMPOLINE_ADDR)) = s_inject_abandon_ap;
#endif
    }
    ap_count = 0;
    for (i = 0; i < cpu_count; i++) {
        const struct cpu_info *ci = acpi_get_cpu_info(i);
        uintptr_t stack_lo;
        uint64_t stack_top;
        uint32_t slot;

        if (!ci || !ci->enabled || i == bsp_index)
            continue;
        if (ap_count + 1u >= MAX_CPUS) {
            klog(LOG_WARN, "smp", "MADT lists more than %u CPUs -- the rest are not started",
                 (uint64_t)MAX_CPUS);
            break;
        }
        /* Identity is the claim key, so it must be unique: a duplicate (or the
         * BSP's own ID) would let one CPU match two records. */
        if ((uint32_t)ci->apic_id == cpu_data[0].lapic_id ||
            ap_rec_apic_in_use(recs, MAX_CPUS, ci->apic_id)) {
            klog(LOG_ERROR, "smp", "MADT entry %u repeats APIC ID %u -- not started",
                 (uint64_t)i, (uint64_t)ci->apic_id);
            continue;
        }

        /* Per-AP kernel stack at its direct-map address with a guard page
         * below it (kstack.h). Never launch an AP on an unguarded stack: an
         * overflow would cross silently into whatever sits below. Skipping
         * the AP costs one CPU and says so. */
        stack_lo = kstack_alloc(AP_STACK_PAGES, "GUARD: AP kernel stack overflow");
        if (!stack_lo) {
            klog(LOG_ERROR, "smp", "No guarded stack for AP %u -- skipping this AP",
                 (uint64_t)i);
            continue;
        }
        stack_top = (uint64_t)kstack_top(stack_lo, AP_STACK_PAGES);

        /* Its own TSS: rsp0 + guarded IST1-3. Without one the AP would take an
         * NMI on the TR its INIT left (base 0). */
        slot = ap_count + 1u;
        if (!gdt_install_ap_tss(slot, stack_top)) {
            (void)ap_stack_release(stack_lo);
            continue;
        }
        ap_count = slot;

        cpu_data[slot].rsp0 = stack_top;
        /* gs:0 and the CPU index are valid from the trampoline's GS_BASE
         * write on, before ap_entry runs a line of C. */
        cpu_data[slot].self = &cpu_data[slot];
        cpu_data[slot].cpu_id = slot;
        /* EXPECTED apic_id: the AP's C identity guard re-checks its live ID
         * against this, a second net behind the record claim. */
        cpu_data[slot].lapic_id = ci->apic_id;
        /* STARTING is the value the AP will CAS to READY. */
        cpu_data[slot].ap_bringup_state = AP_BRINGUP_STARTING;

        /* Cannot fail: slot is fresh (EMPTY since the zeroing above) and
         * stack_top is non-zero. PREPARED reserves the identity for the
         * duplicate check on the next MADT entry. */
        (void)ap_rec_prepare(&recs[slot], ci->apic_id, stack_top);
    }

    /* ---- Pass 2: INIT every prepared AP, then ONE settle ----
     * Each target gets its own INIT assert + de-assert (never the broadcast
     * Init Level De-Assert). An INITed AP waits for SIPI indefinitely, so the
     * one 10 ms settle measured from the LAST INIT serves all of them, instead
     * of 10 ms per AP. */
    smp_mb();
    smp_wait_begin(&ipi_wait, AP_IPI_PASS_US);
    for (i = 1; i <= ap_count && ipi_rc == 0; i++)
        ipi_rc = lapic_send_init((uint8_t)cpu_data[i].lapic_id, &ipi_wait);
    if (ap_count && ipi_rc == 0)
        smp_delay_us(10000);

    /* ---- Pass 3: start every AP, then resolve each as it answers ----
     * The response windows overlap: each AP works on its own record, stack and
     * slot, so a dead one costs the boot one window, not one window each, and
     * no healthy AP waits behind it. */
    {
        static const uint32_t window_ms[2] = { 100u, 50u };   /* first SIPI, second SIPI */
        uint32_t pending = 0, sent = 0, w, ms;

        for (i = 1; i <= ap_count; i++) {
            /* Arm LAST: every field the AP reads is already in place, and the
             * release store publishes them with the state. */
            __atomic_store_n(&recs[i].state, AP_REC_ARMED, __ATOMIC_RELEASE);
            klog(LOG_DEBUG, "smp", "Starting AP %u (LAPIC ID=%u)...",
                 (uint64_t)i, (uint64_t)cpu_data[i].lapic_id);
            pending |= 1u << i;
        }
        smp_mb();
        window_ticks = system_get_ticks();

        /* A send failure stops the sending, not the waiting: a CPU that was
         * told to start keeps both windows. */
        for (w = 0; w < 2u && pending; w++) {
            /* SIPI (vector 0x08 -> phys 0x8000), then the protocol's 200 us
             * minimum before anything else. A CPU already running ignores it. */
            smp_wait_begin(&ipi_wait, AP_IPI_PASS_US);
            for (i = 1; i <= ap_count && ipi_rc == 0; i++) {
                if (!(pending & (1u << i)))
                    continue;
#ifdef KERNEL_TESTS
                if (s_inject_late_ap == i)
                    continue;
#endif
                ipi_rc = lapic_send_sipi((uint8_t)cpu_data[i].lapic_id,
                                         AP_TRAMPOLINE_ADDR >> 12, &ipi_wait);
                if (ipi_rc == 0)
                    sent |= 1u << i;
            }
            /* A CPU that was never told to start gets no response window. */
            for (i = 1; i <= ap_count && ipi_rc != 0; i++) {
                if ((pending & ~sent) & (1u << i)) {
                    smp_resolve_ap(recs, i, &revoked);
                    pending &= ~(1u << i);
                }
            }
            if (!pending)
                break;
            smp_delay_us(200);

            /* The window counts polls, not elapsed time: a host that stops
             * the whole machine for a while must not use up the time its
             * CPUs have to answer. */
            /* The waited-on signal is READY, not membership: membership is
             * this loop's to grant, and an AP that reached READY has nothing
             * left to do that the BSP could observe half-finished. */
            for (ms = 0; pending; ms++) {
                for (i = 1; i <= ap_count; i++) {
                    if ((pending & (1u << i)) && ap_bringup_is_ready(i)) {
                        smp_resolve_ap(recs, i, &revoked);
                        pending &= ~(1u << i);
                    }
                }
                if (!pending || ms == window_ms[w])
                    break;
                smp_poll_pause();
                polls++;
            }
        }
        /* Both windows closed: whatever has not answered is abandoned. */
        for (i = 1; i <= ap_count; i++)
            if (pending & (1u << i))
                smp_resolve_ap(recs, i, &revoked);
        window_ticks = system_get_ticks() - window_ticks;
        /* Every slot has its verdict. The revoke proves no consumer remains for
         * a revoked slot's stack and TSS: the AP can only park before its first
         * stack access. */
        for (i = 1; i <= ap_count; i++) {
            if (!(revoked & (1u << i)))
                continue;
            recs[i].stack = 0;
            if ((gdt_release_ap_tss(i) |
                 ap_stack_release((uintptr_t)(cpu_data[i].rsp0 - AP_STACK_SIZE))) != 0)
                release_failed |= 1u << i;
            cpu_data[i].rsp0 = 0;
        }
#ifdef KERNEL_TESTS
        smp_run_injected_ap(recs, ap_count, ipi_rc == 0);
#endif
        if (ipi_rc != 0)
            klog(LOG_WARN, "smp",
                 "the local APIC never finished sending a startup IPI -- no further CPU is started");
        klog(LOG_INFO, "smp", "response windows closed after %u polls, %u ms by the tick", (uint64_t)polls,
             window_ticks * 1000u / (system_get_freq() ? system_get_freq() : 1u));
    }

    /* Emit each online AP's "online" line + CPU-hardening audit from the BSP,
     * gated on that AP's own online-mask bit. The mask is the single
     * publication point (release-written last by the AP), so the live count and
     * the audit derive from the same word -- they cannot diverge, and the
     * acquire/release edge makes the AP's lapic_id + ap_cpu_harden() snapshot
     * visible here. An AP that never published is neither counted nor audited
     * (consistent). BSP-side emission
     * keeps unbounded serial I/O off the AP bringup critical path. */
    /* CPU register audit trail (TODO-09-boot S9): capture + emit the BSP's
     * consolidated [CPU0 AUDIT] line here (Phase 2, IDT loaded -> msr_try_read
     * is live -- it could NOT run at end of Phase 0). APs captured their own
     * snapshot at the ap_cpu_harden() tail; the BSP emits each AP's line in the
     * loop below from the buffered per_cpu_data. */
    cpu_audit_registers(0);
    cpu_audit_log(0);
    smp_record_bsp_tr();

    /* The DISCOVERED count, not the online one and not the prepared one:
     * this is what the machine has, and it moves neither when a CPU parks
     * later (TODO-10 S21) nor when an AP could not be given a stack or a TSS
     * this boot. Slots are assigned from 1 upward, so it still bounds them.
     * The live count comes from the online mask, which each AP published. */
    __atomic_store_n(&present_cpus, smp_madt_present_count(), __ATOMIC_RELEASE);

    for (i = 1; i <= ap_count; i++) {
        const struct cpu_table_readback *rb = smp_cpu_recorded_readback(i);
        const char *low = rb ? smp_cpu_tables_fault(rb, i) : (const char *)0;

        if (low) {
            /* The AP parked itself instead of announcing READY (ap_entry). */
            klog(LOG_FATAL, "smp",
                 "AP %u: %s (GDT %p IDT %p TSS %p GS_BASE %p RSP %p)", (uint64_t)i, low,
                 (void *)rb->gdtr, (void *)rb->idtr, (void *)rb->tss,
                 (void *)rb->gs_base, (void *)rb->rsp);
            boot_halt("An AP runs on a descriptor table, stack or GS_BASE below the higher half");
        }
        if (smp_cpu_is_online(i)) {
            klog(LOG_INFO, "smp", "AP %u online (LAPIC ID=%u)",
                 (uint64_t)i, (uint64_t)cpu_data[i].lapic_id);
#ifdef KERNEL_TESTS
            /* For the smoke test to read. smp_cpu_tables_fault already judged
             * these, so a shipped boot does not spend 15 ms of serial line per
             * CPU repeating them. */
            if (rb)
                klog(LOG_INFO, "smp",
                     "AP %u high: POST16 0x%x RSP %p GS_BASE %p IST %p (GDT %p IDT %p TSS %p)",
                     (uint64_t)i, (uint64_t)__atomic_load_n(&s_ap_stage[i], __ATOMIC_ACQUIRE),
                     (void *)rb->rsp, (void *)rb->gs_base,
                     (void *)gdt_get_cpu_ist(i, 1), (void *)rb->gdtr,
                     (void *)rb->idtr, (void *)rb->tss);
#endif
            ap_cpu_harden_log(i);
            cpu_audit_log(i);
            /* Each AP must run on its OWN TSS (rsp0 + IST): a shared or absent
             * one turns the first NMI on two CPUs into a corrupted stack. */
            if (cpu_data[i].tr_selector != gdt_tss_selector(i))
                klog(LOG_ERROR, "smp", "AP %u loaded TR 0x%x, expected 0x%x",
                     (uint64_t)i, (uint64_t)cpu_data[i].tr_selector,
                     (uint64_t)gdt_tss_selector(i));
            if (!cpu_data[i].syscall_fast_ok)
                klog(LOG_ERROR, "smp",
                     "AP %u failed SYSCALL/SYSRET MSR verification",
                     (uint64_t)i);
        } else {
            uint16_t c_stage = __atomic_load_n(&s_ap_stage[i], __ATOMIC_ACQUIRE);
            uint16_t t_stage = ((volatile uint16_t *)(s_ap_env + (AP_POST_BASE - AP_TRAMPOLINE_ADDR)))[i];

            uint16_t stage = c_stage ? c_stage : t_stage;
            int has_stack = cpu_data[i].rsp0 != 0, has_tss = gdt_get_cpu_ist(i, 1) != 0;
            int guarded = has_stack && gdt_cpu_ists_guarded(i) &&
                          vmm_guard_installed((uintptr_t)cpu_data[i].rsp0 - AP_STACK_SIZE - 1u);
            const char *own = has_stack && has_tss && !guarded ? "its stack and TSS stay reserved UNGUARDED"
                            : has_stack && has_tss ? "its stack and TSS stay reserved, guarded"
                            : (release_failed >> i) & 1u ? "its stack or TSS is not released yet"
                            : !has_stack && !has_tss ? "its stack and TSS were released"
                            : "its stack and TSS disagree";

            /* Name how far it got: an AP that recorded its high tables ran
             * and was parked by the verdict; anything short of that never
             * finished starting. "Did not respond" for the first would send
             * a reader after a dead CPU that is in fact parked and healthy. */
            /* And who owns its stack: a slot whose claim was revoked gave
             * its stack and TSS back (rsp0 cleared); one that claimed keeps
             * them for good, because a parked CPU still runs on them. */
            if (__atomic_load_n(&recs[i].state, __ATOMIC_ACQUIRE) == AP_REC_REVOKED)
                klog(LOG_WARN, "smp",
                     "AP %u (LAPIC ID=%u) never claimed its bringup record -- not started (last stage 0x%x); %s",
                     (uint64_t)i, (uint64_t)cpu_data[i].lapic_id, (uint64_t)stage, own);
            else if (stage == POST16_AP_PARKED)
                klog(LOG_WARN, "smp", "AP %u reached high code (stage 0x%x) and was parked unpublished; %s",
                     (uint64_t)i, (uint64_t)stage,
                     own);
            else
                klog(LOG_WARN, "smp", "AP %u did not finish starting (last stage 0x%x); %s",
                     (uint64_t)i, (uint64_t)stage,
                     own);
        }
    }

    /* If any AP failed feature validation it recorded the fault and halted
     * (it could not bug-check itself safely); raise 0x3E here on the BSP where
     * the panic path is feature-safe (TODO-09-boot S6). No-op if all APs passed. */
    cpu_features_check_ap_faults();

    /* Publish the global feature intersection now that the online set is fixed
     * (TODO-09-boot S6). Done here, after the is_online acquire pass above, so
     * a late/timed-out AP cannot downgrade the published mask. */
    cpu_features_finalize_global();

    /* Per-CPU register consistency verdict (TODO-09-boot S9), after the online
     * set is fixed: one [SMP] All N CPUs register-consistent line or per-CPU
     * divergence WARNs. */
    cpu_audit_consistency_check(smp_cpu_count());

    /* Arm the periodic CR-pin verify-IPI (TODO-09-boot S10): the online set is
     * fixed and APs are parked with IRQs enabled, so the BSP timer tick can now
     * broadcast re-verify IPIs that the APs service. */
    cpu_cr_verify_ipi_init();

    /* Arm the stop-the-world barrier IPI (TODO-26 S26) in the same window and
     * for the same reason: the online set is fixed and every AP is parked with
     * IRQs enabled, so a target can actually take the vector. Registered here
     * rather than at IDT setup because begin() refuses until it is, and a
     * round whose targets have no handler could only ever time out. */
    smp_rendezvous_ipi_init();

    /* Same window, same reason: every AP can now take the wake vector. */
    smp_wake_ipi_init();

    /* Layer 2 (runtime verification at init) for the two-word membership
     * design. The subset invariant -- every mask bit implies is_online -- is
     * asserted in prose and unit-tested over synthetic words, neither of which
     * can observe the LIVE kernel state where the two words could actually
     * diverge. Checked here, once, where the online set is fixed. A violation
     * is a WARN rather than a halt: the mask is the conservative word, so a
     * divergence under-reports rather than dispatching to a dead CPU. */
    {
        uint32_t mask = smp_online_mask();
        uint32_t bad = 0;
        for (i = 0; i < MAX_CPUS; i++) {
            if (smp_mask_test(mask, i) &&
                !__atomic_load_n(&cpu_data[i].is_online, __ATOMIC_ACQUIRE))
                bad++;
        }
        if (bad)
            klog(LOG_WARN, "smp",
                 "%u CPU(s) carry an online-mask bit without is_online -- "
                 "membership publication is inconsistent", (uint64_t)bad);
    }

    /* Layer 2 for the terminality property (TODO-10 S27). The unit tests prove
     * the state machine over synthetic words; only here can the LIVE claim be
     * checked -- that every discovered slot reached a verdict before this
     * function returns, so nothing can still join the live set afterwards. A
     * non-terminal slot means an AP is sitting in READY (or was never
     * arbitrated) with the loop already past it, which is precisely the
     * live-but-late join this section closes. WARN rather than halt: the slot
     * has no membership either way, so the machine is under-populated rather
     * than unsafe, and halting a boot over an under-populated CPU set would be
     * a worse outcome than reporting it. */
    {
        uint32_t nonterminal = 0;
        for (i = 1; i <= ap_count && i < MAX_CPUS; i++) {
            if (!smp_ap_bringup_is_terminal(&cpu_data[i].ap_bringup_state))
                nonterminal++;
        }
        if (nonterminal)
            klog(LOG_WARN, "smp",
                 "%u AP slot(s) left bringup without a terminal verdict -- "
                 "the live set is not sealed", (uint64_t)nonterminal);
    }

    {
        uint32_t live = smp_cpu_count();
        klog(LOG_INFO, "smp", "%u of %u CPUs online (BSP + %u APs)",
             (uint64_t)live, (uint64_t)smp_cpu_present_count(),
             (uint64_t)(live - 1));
    }
}

/* ---- Online membership + async claim (TODO-10 S21) ---- */

void smp_mask_set(uint32_t *mask, uint32_t cpu)
{
    if (!mask || cpu >= MAX_CPUS)
        return;
    __atomic_fetch_or(mask, 1u << cpu, __ATOMIC_RELEASE);
}

void smp_mask_clear(uint32_t *mask, uint32_t cpu)
{
    if (!mask || cpu >= MAX_CPUS)
        return;
    __atomic_fetch_and(mask, ~(1u << cpu), __ATOMIC_RELEASE);
}

int smp_mask_test(uint32_t mask, uint32_t cpu)
{
    if (cpu >= MAX_CPUS)
        return 0;
    return (mask & (1u << cpu)) ? 1 : 0;
}

/* Population count by shift-and-add rather than __builtin_popcount: the
 * freestanding kernel links no compiler-rt, and clang lowers the builtin to a
 * __popcountsi2 call whenever it cannot prove POPCNT is available. */
uint32_t smp_mask_count(uint32_t mask)
{
    uint32_t n = 0;
    while (mask) {
        mask &= mask - 1u;
        n++;
    }
    return n;
}

/* ---- Bringup arbitration (TODO-10 S27) ----
 *
 * Four pure transitions over a caller-supplied handshake word. Keeping them
 * word-local rather than pcpu-local is what makes the terminality property
 * testable: the failure this protocol prevents needs an AP stalled at an exact
 * instruction, which no boot on any emulator this repo runs can be asked to
 * produce, but every reachable interleaving of these four is reachable over
 * synthetic words. */

int smp_ap_bringup_ready(uint32_t *state)
{
    uint32_t expected = AP_BRINGUP_STARTING;

    if (!state)
        return 0;

    /* ACQ_REL: the AP's whole local bringup (lapic_id, the ap_cpu_harden()
     * register/feature snapshot) precedes this and must be visible to the BSP
     * that observes READY, because the BSP -- not the AP -- is what publishes
     * this slot's membership afterwards. */
    return __atomic_compare_exchange_n(state, &expected, AP_BRINGUP_READY, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

int smp_bsp_bringup_arbitrate(uint32_t *state)
{
    uint32_t expected = AP_BRINGUP_STARTING;

    if (!state)
        return 0;

    /* Try to REJECT first, and let the failure tell us what the slot really is.
     * Ordering it this way is what removes the window: there is no load-then-act
     * gap for the AP to slip through, because the only value that can defeat
     * this CAS is one the AP has already committed to (READY), and the AP never
     * leaves READY on its own. Reading the word first and branching would
     * reintroduce exactly the race the section closes. */
    if (__atomic_compare_exchange_n(state, &expected, AP_BRINGUP_ABANDONED, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;   /* we abandoned it -- a late AP now loses its own CAS */

    /* The CAS failed, so `expected` holds the observed value. READY means the
     * AP got there first and the caller must publish. ONLINE means this slot
     * was already accepted (re-arbitration is idempotent, not a second
     * publication). ABANDONED means it was already rejected. */
    if (expected == AP_BRINGUP_READY || expected == AP_BRINGUP_ONLINE)
        return 1;
    return 0;
}

void smp_ap_bringup_accept(uint32_t *state)
{
    if (!state)
        return;

    /* RELEASE, and the ordering here is the whole contract: membership is
     * already published, and this store is what lets the AP leave its wait and
     * enable interrupts. Publishing AFTER it would re-open the live-but-
     * unpublished window. A plain store is correct because the BSP is the sole
     * writer of ONLINE and it only reaches here having observed READY, which
     * the AP never leaves. */
    __atomic_store_n(state, AP_BRINGUP_ONLINE, __ATOMIC_RELEASE);
}

int smp_ap_bringup_is_terminal(const uint32_t *state)
{
    uint32_t s;

    if (!state)
        return 0;
    s = __atomic_load_n(state, __ATOMIC_ACQUIRE);
    return s == AP_BRINGUP_ONLINE || s == AP_BRINGUP_ABANDONED;
}

/* ==========================================================================
 * Stop-the-world CPU rendezvous (TODO-26 S26)
 *
 * Contract, protocol rationale and the DEADLOCK CONTRACT live at the
 * declarations in include/kernel/smp.h. This file implements them.
 *
 * The pure helpers below take a caller-supplied struct so the protocol is
 * provable in unit tests without stopping the running kernel -- the same
 * discipline smp_async_claim_* and smp_*_bringup_* follow. The live wrappers
 * underneath are the only code that touches s_rendezvous.
 * ========================================================================== */

/* THE invariant: a round is open exactly while generation != released_gen. */
int smp_rendezvous_round_active(const struct smp_rendezvous *rv)
{
    if (!rv)
        return 0;
    return __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE) !=
           __atomic_load_n(&rv->released_gen, __ATOMIC_ACQUIRE);
}

int smp_rendezvous_arm(struct smp_rendezvous *rv, uint32_t target_mask,
                       uint32_t owner_slot)
{
    uint64_t gen;

    if (!rv || owner_slot >= SMP_RENDEZVOUS_MASK_BITS)
        return -1;
    /* A target outside the mask width could never acknowledge, so the round
     * could only ever time out. Refuse it as a caller bug rather than spin. */
    if (SMP_RENDEZVOUS_MASK_BITS < 32u &&
        (target_mask >> SMP_RENDEZVOUS_MASK_BITS) != 0u)
        return -1;
    /* The owner is not a target: it is the CPU doing the stopping. A mask
     * naming it would deadlock waiting for an acknowledgement it can never
     * send, because it is spinning in begin() rather than in the handler. */
    if (target_mask & (1u << owner_slot))
        return -1;
    if (smp_rendezvous_round_active(rv))
        return -1;

    __atomic_store_n(&rv->target_mask, target_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&rv->owner_slot_plus1, owner_slot + 1u, __ATOMIC_RELAXED);
    /* Bumping the generation LAST is the arm: every field a parked CPU reads
     * must already be visible when the counter says a round is open. */
    gen = __atomic_load_n(&rv->generation, __ATOMIC_RELAXED);
    __atomic_store_n(&rv->generation, gen + 1u, __ATOMIC_RELEASE);
    return 0;
}

int smp_rendezvous_set_targets(struct smp_rendezvous *rv, uint32_t target_mask,
                               uint32_t owner_slot)
{
    if (!rv || owner_slot >= SMP_RENDEZVOUS_MASK_BITS)
        return -1;
    if (SMP_RENDEZVOUS_MASK_BITS < 32u &&
        (target_mask >> SMP_RENDEZVOUS_MASK_BITS) != 0u)
        return -1;
    if (target_mask & (1u << owner_slot))
        return -1;
    /* Only the owner of an OPEN round may name its targets. Outside a round
     * the field means nothing, and a non-owner writing it would redirect a
     * barrier somebody else is spinning on. */
    if (!smp_rendezvous_round_active(rv))
        return -1;
    if (__atomic_load_n(&rv->owner_slot_plus1, __ATOMIC_ACQUIRE) != owner_slot + 1u)
        return -1;

    __atomic_store_n(&rv->target_mask, target_mask, __ATOMIC_RELEASE);
    return 0;
}

uint64_t smp_rendezvous_ack(struct smp_rendezvous *rv, uint32_t slot)
{
    uint64_t gen;

    if (!rv || slot >= SMP_RENDEZVOUS_MASK_BITS)
        return 0;
    gen = __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE);
    /* The acknowledgement IS the generation, not a bit. A stale value left by
     * a CPU that stalled through a timeout and re-arm simply fails the
     * equality test in smp_rendezvous_complete() -- there is no bitmap for it
     * to contaminate. */
    __atomic_store_n(&rv->ack_gen[slot], gen, __ATOMIC_RELEASE);
    return gen;
}

int smp_rendezvous_complete(const struct smp_rendezvous *rv)
{
    uint64_t gen;
    uint32_t i, tmask;

    if (!rv)
        return 0;
    gen = __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE);
    /* Iterate the mask WIDTH and filter, never a CPU count: a count is live
     * and falls as CPUs park, so it is not a slot bound (CLAUDE.md). */
    tmask = __atomic_load_n(&rv->target_mask, __ATOMIC_ACQUIRE);
    for (i = 0; i < SMP_RENDEZVOUS_MASK_BITS; i++) {
        if (!(tmask & (1u << i)))
            continue;
        if (__atomic_load_n(&rv->ack_gen[i], __ATOMIC_ACQUIRE) != gen)
            return 0;
    }
    return 1;
}

int smp_rendezvous_release(struct smp_rendezvous *rv, uint32_t owner_slot)
{
    uint64_t gen;

    if (!rv || owner_slot >= SMP_RENDEZVOUS_MASK_BITS)
        return -1;
    if (!smp_rendezvous_round_active(rv))
        return -1;
    /* Release is the ONLY way a parked CPU resumes. A CPU that did not arm the
     * round must never be able to perform it, or a stray caller can restart
     * the world underneath the owner. */
    if (__atomic_load_n(&rv->owner_slot_plus1, __ATOMIC_ACQUIRE) != owner_slot + 1u)
        return -1;

    gen = __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE);
    __atomic_store_n(&rv->owner_slot_plus1, 0u, __ATOMIC_RELAXED);
    /* Store-release: every write the owner made inside the window is visible
     * to a CPU that resumes on the matching acquire load in park_step. */
    __atomic_store_n(&rv->released_gen, gen, __ATOMIC_RELEASE);
    return 0;
}

int smp_rendezvous_park_step(struct smp_rendezvous *rv, uint32_t slot)
{
    uint64_t gen;

    if (!rv || slot >= SMP_RENDEZVOUS_MASK_BITS)
        return 0;
    gen = __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE);
    /* Released (or never armed) at the generation we can see: resume. This is
     * also what makes a DELAYED DUPLICATE IPI harmless -- it arrives, finds
     * released_gen == generation, and returns without parking.
     *
     * The generation is RE-READ after released_gen because those are two
     * separate loads: the owner can release round N and arm N+1 between them,
     * and a caller acting on that split snapshot would resume while N+1 is
     * open and targeting it. That is fail-closed for quiescence (its ack_gen
     * stays at N, so N+1 can never complete and begin() times out) but it
     * costs a whole spurious round, and the re-read removes the window. */
    if (__atomic_load_n(&rv->released_gen, __ATOMIC_ACQUIRE) == gen &&
        __atomic_load_n(&rv->generation, __ATOMIC_ACQUIRE) == gen)
        return 0;
    /* Acknowledge a generation CHANGE, not every iteration. Re-reading is what
     * lets a CPU delayed across a timeout and a re-arm join the NEW round
     * instead of leaving it permanently un-acknowledged, but STORING every
     * iteration would have every parked CPU writing a shared cache line in a
     * tight loop for the whole barrier, so the owner's completion scan fights
     * N spinning writers for those lines. The load is cheap and shared; only
     * the store needs to be rare. */
    if (__atomic_load_n(&rv->ack_gen[slot], __ATOMIC_ACQUIRE) != gen)
        __atomic_store_n(&rv->ack_gen[slot], gen, __ATOMIC_RELEASE);
    return 1;
}

/* ---- Live wrappers ---- */

/* The kernel's own rendezvous. Zero-initialised, so generation == released_gen
 * == 0 and no round is open before anything runs -- which is what makes the
 * publish-path backstop below inert during boot. */
static struct smp_rendezvous s_rendezvous;

/* Set once the barrier IPI handler is registered. begin() refuses before this,
 * because a target that has no handler installed cannot acknowledge and the
 * round would only ever time out. */
static volatile int s_rendezvous_ipi_ready;

/* Per-CPU count of completed parks: bumped once by the handler AFTER its park
 * loop exits. This is the only positive evidence in the system that a target
 * actually RESUMED -- membership cannot serve, because the barrier never
 * changes it and a permanently-parked CPU still reads as online. */
static uint32_t s_rendezvous_resumed[SMP_RENDEZVOUS_MASK_BITS];

uint32_t smp_rendezvous_resume_count(uint32_t slot)
{
    if (slot >= SMP_RENDEZVOUS_MASK_BITS)
        return 0u;
    return __atomic_load_n(&s_rendezvous_resumed[slot], __ATOMIC_ACQUIRE);
}

/* The owner's interrupt state at the moment it armed, restored by end() (and
 * by every failure path in begin()). Owner-only, and only ever touched while
 * the owner holds the round, so it needs no synchronisation of its own. It is
 * deliberately NOT a field of struct smp_rendezvous: the pure protocol has no
 * notion of an interrupt flag, and putting it there would make it look like
 * something the barrier algorithm reasons about. */
static uint64_t s_rendezvous_owner_flags;

/* Interrupt masking uses the SHARED local_irq_save/local_irq_restore from
 * sched/spinlock.h rather than a fourth private copy of the pushfq/cli idiom
 * (acpi.c, lapic.c and framebuffer.c already carry their own). */

int smp_rendezvous_in_progress(void)
{
    return smp_rendezvous_round_active(&s_rendezvous);
}

/* AP-side barrier handler. EOI FIRST, then spin: retiring 0xF9 from the LAPIC
 * in-service state before parking means the LAPIC is not left holding a
 * priority for the whole barrier. Nothing can nest here regardless -- an
 * interrupt gate leaves IF clear for the duration.
 *
 * This handler SPINS, which no other handler in this kernel does. That is the
 * point of the primitive and it is why the DEADLOCK CONTRACT in smp.h forbids
 * any synchronous cross-CPU operation inside the window: every maskable
 * interrupt for this CPU, including a TLB shootdown, waits until release. */
static uint64_t rendezvous_ipi_handler(struct interrupt_frame *frame)
{
    uint32_t slot = smp_cpu_id();
    int parked = 0;

    lapic_eoi();
    while (smp_rendezvous_park_step(&s_rendezvous, slot)) {
        parked = 1;
        __asm__ volatile("pause");
    }
    /* Only a CPU that actually parked counts. A duplicate IPI delivered when
     * no round is open falls straight through the loop, and letting that bump
     * the counter would make the witness report a resumption that never had a
     * park to resume from. */
    if (parked && slot < SMP_RENDEZVOUS_MASK_BITS)
        __atomic_fetch_add(&s_rendezvous_resumed[slot], 1u, __ATOMIC_RELEASE);
    return (uint64_t)frame;
}

/* ---- Idle-CPU wake IPI ---------------------------------------------------- */

static volatile int s_wake_ipi_ready;

#ifdef KERNEL_TESTS
static uint32_t s_wake_ipi_taken[MAX_CPUS];
static uint32_t s_wake_ipi_sends[MAX_CPUS];

uint32_t smp_wake_ipi_sends_test(uint32_t cpu)
{
    return cpu < MAX_CPUS ? __atomic_load_n(&s_wake_ipi_sends[cpu], __ATOMIC_ACQUIRE) : 0u;
}

uint32_t smp_wake_ipi_taken_test(uint32_t cpu)
{
    return cpu < MAX_CPUS ? __atomic_load_n(&s_wake_ipi_taken[cpu], __ATOMIC_ACQUIRE) : 0u;
}
#endif

static uint64_t wake_ipi_handler(struct interrupt_frame *frame)
{
#ifdef KERNEL_TESTS
    struct per_cpu_data *me = smp_this_cpu();
    if (me && me->cpu_id < MAX_CPUS)
        __atomic_fetch_add(&s_wake_ipi_taken[me->cpu_id], 1u, __ATOMIC_RELEASE);
#endif
    lapic_eoi();
    return (uint64_t)frame;
}

static void smp_wake_ipi_init(void)
{
    idt_register_handler(VECTOR_IPI_WAKE, wake_ipi_handler);
    __atomic_store_n(&s_wake_ipi_ready, 1, __ATOMIC_RELEASE);
}

int smp_wake_cpu(uint32_t cpu)
{
    struct per_cpu_data *me = smp_this_cpu();
    struct per_cpu_data *target;

    if (!__atomic_load_n(&s_wake_ipi_ready, __ATOMIC_ACQUIRE))
        return 0;
    if (cpu >= MAX_CPUS || (me && me->cpu_id == cpu) || !smp_cpu_is_online(cpu))
        return 0;
    target = smp_get_cpu(cpu);
    if (!target)
        return 0;
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_wake_ipi_sends[cpu], 1u, __ATOMIC_RELEASE);
#endif
    return lapic_send_ipi_nowait((uint8_t)target->lapic_id, VECTOR_IPI_WAKE);
}

void smp_rendezvous_ipi_init(void)
{
    idt_register_handler(VECTOR_IPI_RENDEZVOUS, rendezvous_ipi_handler);
    __atomic_store_n(&s_rendezvous_ipi_ready, 1, __ATOMIC_RELEASE);
    klog(LOG_INFO, "smp",
         "stop-the-world rendezvous armed (vector 0x%x)",
         (uint64_t)VECTOR_IPI_RENDEZVOUS);
}

int smp_rendezvous_begin(uint32_t timeout_ms)
{
    uint32_t self = smp_cpu_id();
    uint32_t targets = 0u;
    uint32_t online_snapshot;
    uint32_t i;
    uint64_t flags;
    smp_wait_t wait;

    if (timeout_ms == 0u)
        timeout_ms = SMP_RENDEZVOUS_TIMEOUT_MS;

    /* BSP-only, matching acpi_enter_sleep_state(): the owner spins here rather
     * than in the handler, so an AP owner would be a target of its own round. */
    if (self != 0u) {
        klog(LOG_ERROR, "smp",
             "rendezvous refused: CPU %u is not the BSP", (uint64_t)self);
        return -1;
    }
    if (!__atomic_load_n(&s_rendezvous_ipi_ready, __ATOMIC_ACQUIRE)) {
        klog(LOG_ERROR, "smp",
             "rendezvous refused: barrier IPI handler not registered");
        return -1;
    }

    /* MASK INTERRUPTS BEFORE ARMING, and keep them masked until end(). An
     * owner that stayed preemptible could be switched out by its own LAPIC
     * timer after some or all APs had parked, at which point nothing is left
     * running to observe the timeout or perform the release, and the parked
     * CPUs never resume. Every path out of this function restores the saved
     * state except the successful one, which hands it to end(). */
    flags = local_irq_save();

    /* START THE CLOCK BEFORE ANY WORK THE TIMEOUT IS SUPPOSED TO BOUND. The
     * IPI sends below are not free: lapic_send_ipi() can spin up to a million
     * ICR delivery-status polls PER TARGET and reports no failure, so sampling
     * the deadline after the send loop would leave the owner at IF=0 with APs
     * parked for an unaccounted multiple of the requested bound. */
    smp_wait_begin(&wait, timeout_ms * 1000u);

    /* ARM FIRST, WITH NO TARGETS, then snapshot. The generation bump is what
     * closes admission, so opening the round before the scan is what makes the
     * scan trustworthy: scanning first leaves a window where a CPU passes the
     * not-yet-closed admission check, misses the snapshot, and comes online
     * executing and untargeted -- the round then completes while it runs,
     * which is exactly the guarantee this primitive exists to provide. */
    if (smp_rendezvous_arm(&s_rendezvous, 0u, self) != 0) {
        local_irq_restore(flags);
        klog(LOG_ERROR, "smp",
             "rendezvous refused: a round is already open");
        return -1;
    }
    s_rendezvous_owner_flags = flags;

    /* ONE snapshot, taken ONCE. smp_cpu_is_online() re-loads the online mask
     * on every call, so a per-slot scan produces a target set that never
     * existed atomically: a CPU retracting mid-scan can be dropped after
     * earlier slots were already read against a mask that still contained it.
     * Read the word once and derive everything from that value. */
    online_snapshot = smp_online_mask();
    targets = online_snapshot & ~(1u << self);
    if (MAX_CPUS < SMP_RENDEZVOUS_MASK_BITS)
        targets &= (uint32_t)((1ull << MAX_CPUS) - 1ull);
    /* NOT discarded. This is the one call whose failure would leave the round
     * open with an EMPTY target set, so completion is instantly true and
     * begin() returns success over a world that was never stopped -- fail
     * OPEN, which is the single outcome this primitive exists to prevent.
     * Unreachable today (this CPU owns the round, the round is open, and the
     * `i != self` filter above cannot put the owner in the mask), so it is a
     * loud refusal like the two backstops in smp_publish_cpu_online() rather
     * than a live path. */
    if (smp_rendezvous_set_targets(&s_rendezvous, targets, self) != 0) {
        (void)smp_rendezvous_release(&s_rendezvous, self);
        local_irq_restore(flags);
        klog(LOG_ERROR, "smp",
             "rendezvous refused: target set rejected (mask 0x%x)",
             (uint64_t)targets);
        return -1;
    }

    /* Uniprocessor is a real case, not a skip: the round is open and balanced
     * by end(), there is simply nobody to signal. */
    if (targets == 0u)
        return 0;

    for (i = 0; i < SMP_RENDEZVOUS_MASK_BITS && i < MAX_CPUS; i++) {
        struct per_cpu_data *pc;
        if (!(targets & (1u << i)))
            continue;
        pc = smp_get_cpu(i);
        if (!pc)
            continue;
        /* THE DEADLINE MUST BOUND THE SEND ITSELF, not just the gaps between
         * sends. lapic_send_ipi() returns void and can spin up to a million
         * ICR delivery-status reads internally, so once inside it the budget
         * is powerless and one stuck ICR can hold the owner at IF=0 far past
         * the caller's timeout with other CPUs already parked. The _nowait
         * variant does a single status check and reports whether it wrote, so
         * the retry loop is OURS and every iteration re-checks the deadline. */
        while (!lapic_send_ipi_nowait((uint8_t)pc->lapic_id,
                                      VECTOR_IPI_RENDEZVOUS)) {
            if (smp_wait_over(&wait))
                goto send_deadline;
            __asm__ volatile("pause");
        }
    }

send_deadline:
    while (!smp_rendezvous_complete(&s_rendezvous)) {
        if (smp_wait_over(&wait)) {
            /* FAIL CLOSED. Release whoever did park before returning: a
             * partial rendezvous reported as success is the hazard this
             * primitive exists to prevent, and CPUs left parked behind a
             * failed begin() would never resume. Restore the owner's
             * interrupt state before logging, so the klog (which busy-waits on
             * the UART) does not run with interrupts masked for no reason. */
            (void)smp_rendezvous_release(&s_rendezvous, self);
            s_rendezvous_owner_flags = 0u;
            local_irq_restore(flags);
            klog(LOG_ERROR, "smp",
                 "rendezvous timed out after %u ms -- world NOT stopped",
                 (uint64_t)timeout_ms);
            return -1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

int smp_rendezvous_end(void)
{
    uint32_t self = smp_cpu_id();
    uint64_t flags;

    /* Release FIRST. It is what proves this CPU owns an open round, and the
     * saved-flags static must not even be READ by a CPU that does not -- a
     * refused caller reading it would be an unsynchronised read of another
     * CPU's state, which is exactly what the owner-only justification claims
     * cannot happen. */
    if (smp_rendezvous_release(&s_rendezvous, self) != 0) {
        klog(LOG_ERROR, "smp",
             "rendezvous release refused on CPU %u (not the owner, or no open round)",
             (uint64_t)self);
        return -1;
    }
    flags = s_rendezvous_owner_flags;
    s_rendezvous_owner_flags = 0u;
    local_irq_restore(flags);
    return 0;
}

int smp_publish_cpu_online(struct per_cpu_data *pcpu)
{
    if (!pcpu)
        return -1;

    /* A slot past the mask's width would go live with no mask bit -- the
     * live-but-uncounted state this section exists to eliminate, produced
     * silently. Unreachable today (acpi.c caps discovery at MAX_CPUS and the
     * _Static_assert pins MAX_CPUS <= the mask width), so this is a loud
     * backstop rather than a live path, but a bare return here is exactly the
     * silence that would make the next bug unfindable. */
    if (pcpu->cpu_id >= MAX_CPUS) {
        klog(LOG_ERROR, "smp",
             "CPU %u is past MAX_CPUS (%u) -- cannot publish online membership",
             (uint64_t)pcpu->cpu_id, (uint64_t)MAX_CPUS);
        return -1;
    }
    /* The MASK BIT IS THE PUBLICATION POINT, and it is written LAST. Every
     * wait loop in bringup keys off it (smp_cpu_is_online), so an AP stalled
     * by an SMI part-way through this sequence cannot be observed as complete:
     * before this section the BSP waited on is_online, which meant a stall
     * after that store let smp_init finish, topology_init cache the CPU as
     * permanently offline, and the first async group omit a CPU that then went
     * live. Writing the mask last also keeps the mask a SUBSET of is_online,
     * so no consumer can ever count a CPU the per-CPU flag does not claim. */
    /* ADMISSION BACKSTOP (TODO-26 S26). A CPU that comes online while a
     * stop-the-world round is open would be live and NOT in that round's
     * target snapshot -- the world would not actually be stopped, and nothing
     * downstream could tell. Unreachable today by construction: the BSP is the
     * sole caller of this function (it publishes on behalf of each AP inside
     * smp_init(), see the bringup arbitration loop) and is also the only legal
     * rendezvous owner, so one CPU would have to be in both places at once.
     * That is precisely why it is a loud refusal rather than a wait -- if it
     * ever fires, a second publisher has appeared and the invariant is gone. */
    if (smp_rendezvous_round_active(&s_rendezvous)) {
        klog(LOG_ERROR, "smp",
             "CPU %u refused online publication: a stop-the-world round is open",
             (uint64_t)pcpu->cpu_id);
        return -1;
    }

    smp_async_claim_publish_idle(&pcpu->async_claim);
    __atomic_store_n(&pcpu->is_online, 1u, __ATOMIC_RELEASE);
    smp_mask_set(&online_mask, pcpu->cpu_id);
    return 0;
}

void smp_retract_cpu_online(struct per_cpu_data *pcpu)
{
    if (!pcpu)
        return;

    /* The GLOBAL word is gated on a GS-INDEPENDENT identity check; the per-CPU
     * words are not. The gate was added when the panic async-fault branch
     * reached its pcpu through smp_this_cpu(), which SILENTLY substitutes
     * &cpu_data[0] when GS reads zero -- and the mask clear is indexed by
     * pcpu->cpu_id, so that fallback would clear the BSP's bit and drop a
     * RUNNING BSP out of every membership consumer.
     *
     * THAT CALLER NO LONGER TOUCHES GS: it resolves its slot through
     * smp_cpu_by_apic_id(). The gate stays anyway, and the reason is now a
     * different and better one -- it makes the guarantee LOCAL to this function
     * instead of inherited from one caller's discipline, and a future caller
     * arriving with a GS-derived pointer is exactly what it must keep refusing.
     * cpu_panic_safe_apic_id() derives the id from CPUID, which no GS state can
     * corrupt -- the identity rule section 20 adopted for the serial lock.
     *
     * Scoping the check to the mask alone is deliberate: a CPU that cannot
     * prove its identity must not edit shared state, but the per-CPU park and
     * is_online clear below are exactly what this path did before this section,
     * so refusing them as well would trade a narrow new hazard for the old
     * 10-second async stall.
     *
     * Mask bit FIRST, so no window exists in which a consumer still counts a
     * CPU that has already stopped answering. Panic-path safe: three atomics,
     * no lock, no allocation, no klog. */
    /* MATCHED IN THE PANIC-SAFE DOMAIN, not against lapic_id. This test used to
     * compare `pcpu->lapic_id` with cpu_panic_safe_apic_id(), which are
     * different derivations -- the MADT/LAPIC-register id against the CPUID
     * leaf-1 initial apic id -- and cpu_security.h is explicit that a panic-safe
     * id is only ever compared with another panic-safe id. They agree on every
     * machine this repo supports, which is what would have made the failure
     * silent and confined to the firmware that remaps them: the caller resolves
     * its slot in the panic-safe domain and succeeds, this test then refuses,
     * and the CPU halts while still set in the online mask. Every later async
     * group would select it and wait out the full barrier deadline for a CPU
     * that can never answer, which is the stall the retract exists to prevent.
     *
     * A slot whose id was never published reads 0 and matches nothing, so the
     * mask clear is refused there too. That is the conservative direction: an
     * unidentifiable CPU must not edit shared state. */
    if (smp_retract_may_clear_mask(pcpu->panic_safe_id_plus1,
                                   cpu_panic_safe_apic_id()))
        smp_mask_clear(&online_mask, pcpu->cpu_id);
    smp_async_claim_park(&pcpu->async_claim);
    __atomic_store_n(&pcpu->is_online, 0u, __ATOMIC_RELEASE);
}

#ifdef KERNEL_TESTS
int smp_test_park_cpu(uint32_t cpu)
{
    struct per_cpu_data *pcpu;
    uint32_t live_before, present_before, topo_before, mask_before;
    uint32_t live_after,  present_after,  topo_after,  mask_after;
    int ok = 1;

    /* IT PARKS THE BOOKKEEPING, NOT THE CPU. panic.c's park is real because the
     * CPU that calls it is on its way to halting with interrupts masked; this
     * one runs on the BSP against a target that is sitting in `sti; hlt` and
     * stays there, taking interrupts. So after the injection the kernel
     * believes a still-executing CPU is gone -- which is exactly the state the
     * accounting consumers must survive and therefore what this exercises, but
     * it is NOT a model of a dead CPU. One consequence worth naming: the CR0/CR4
     * pin re-verify IPI filters on is_online, so the injected CPU permanently
     * drops out of security re-verification for the rest of that boot. There is
     * no unpark path. Test-only, one-shot, and never on a released kernel.
     *
     * Slot 0 is the BSP and is never a legal target: parking the CPU running
     * this code would retract the caller out from under itself. */
    /* A REJECTED TARGET IS A TEST FAILURE, NOT A NO-OP. Returning 0 silently
     * here let a requested degraded-CPU scenario simply not happen while the
     * boot continued to a clean "Boot complete" -- so a completion-based
     * harness would pass having proven nothing. Every rejection says so, with
     * the reason, on the same [S27] marker the success path uses. */
    if (cpu == 0 || cpu >= MAX_CPUS) {
        klog(LOG_ERROR, "SMP", "[S27] park REJECTED: CPU%u is not a legal "
             "target (slot 0 is the BSP; max is %u)", cpu, (uint32_t)MAX_CPUS - 1);
        return 0;
    }
    pcpu = smp_get_cpu(cpu);
    if (!pcpu) {
        klog(LOG_ERROR, "SMP", "[S27] park REJECTED: no per-CPU block for CPU%u",
             cpu);
        return 0;
    }
    if (!smp_cpu_is_online(cpu)) {
        klog(LOG_ERROR, "SMP", "[S27] park REJECTED: CPU%u is not online, so "
             "parking it would prove nothing about a live-count fall", cpu);
        return 0;
    }

    live_before    = smp_cpu_count();
    present_before = smp_cpu_present_count();
    topo_before    = g_topo_cpu_count;
    mask_before    = smp_online_mask();

    /* NOT smp_retract_cpu_online(): that gates its mask clear on the CALLER's
     * own CPUID identity, because its only real caller is a CPU parking ITSELF
     * from the panic path. The BSP retracting a DIFFERENT slot fails that check
     * and would clear is_online while leaving the mask bit set -- the exact
     * mask/is_online divergence the publication order exists to prevent. This
     * is an orderly BSP-driven injection, not a self-park, so it performs the
     * same three atomics in the same order, indexed by the TARGET.
     *
     * Mask bit FIRST (the publication point), then the async claim, then
     * is_online -- so no consumer can observe a CPU counted as live that has
     * already stopped answering. */
    smp_mask_clear(&online_mask, cpu);
    smp_async_claim_park(&pcpu->async_claim);
    __atomic_store_n(&pcpu->is_online, 0u, __ATOMIC_RELEASE);

    live_after    = smp_cpu_count();
    present_after = smp_cpu_present_count();
    topo_after    = g_topo_cpu_count;
    mask_after    = smp_online_mask();

    /* The four relations section 27 exists to prove. A CPU count is not a slot
     * bound and the two counts are not interchangeable: LIVE falls when a CPU
     * parks, PRESENT is the discovery snapshot and must not move, and topology
     * keeps its discovered slot binding either way. */
    if (live_after + 1u != live_before) {
        klog(LOG_ERROR, "SMP", "[S27] live count %u -> %u parking CPU%u "
             "(expected a fall of exactly 1)", live_before, live_after, cpu);
        ok = 0;
    }
    if (present_after != present_before) {
        klog(LOG_ERROR, "SMP", "[S27] PRESENT count moved %u -> %u parking "
             "CPU%u -- the discovery snapshot must not track liveness",
             present_before, present_after, cpu);
        ok = 0;
    }
    if (topo_after != topo_before) {
        klog(LOG_ERROR, "SMP", "[S27] topology count moved %u -> %u parking "
             "CPU%u -- slot bindings are discovery-scoped",
             topo_before, topo_after, cpu);
        ok = 0;
    }
    if (mask_after & (1u << cpu)) {
        klog(LOG_ERROR, "SMP", "[S27] CPU%u still set in the online mask "
             "(0x%x) after parking", cpu, mask_after);
        ok = 0;
    }
    /* The mask IS the live count's source, and every NT-facing consumer
     * (PEB NumberOfProcessors, the NUMBER_OF_PROCESSORS registry/env value)
     * reads smp_cpu_count(). Pinning popcount(mask) == live count is therefore
     * what makes "NtQuerySystemInformation agrees with the mask" hold, rather
     * than asserting each consumer's copy separately. */
    if (smp_mask_count(mask_after) != live_after) {
        klog(LOG_ERROR, "SMP", "[S27] online mask 0x%x has %u bits but the live "
             "count reads %u -- NT processor reporting would disagree",
             mask_after, smp_mask_count(mask_after), live_after);
        ok = 0;
    }
    if (smp_cpu_is_online(cpu)) {
        klog(LOG_ERROR, "SMP", "[S27] CPU%u still reports online after parking",
             cpu);
        ok = 0;
    }

    klog(ok ? LOG_INFO : LOG_ERROR, "SMP",
         "[S27] parked CPU%u: live %u->%u, present %u (held), topo %u (held), "
         "mask 0x%x->0x%x -- %s",
         cpu, live_before, live_after, present_after, topo_after,
         mask_before, mask_after, ok ? "consistent" : "INCONSISTENT");
    return ok;
}
#endif /* KERNEL_TESTS */

int smp_async_claim_dispatch(uint32_t *claim, uint32_t *out_gen)
{
    uint32_t cur;

    if (!claim)
        return 0;

    cur = __atomic_load_n(claim, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t gen, next;

        /* OFFLINE means the CPU cannot answer; BUSY means a dispatch this
         * word still owns never completed (a timed-out worker the BSP
         * deliberately left running); RESERVED means another dispatch is
         * mid-publication. None is dispatchable, and BUSY staying un-reusable
         * is the point of the claim, not a leak. */
        if (SMP_ASYNC_STATE_OF(cur) != SMP_ASYNC_IDLE)
            return 0;

        gen  = (SMP_ASYNC_GEN_OF(cur) + 1u) & SMP_ASYNC_GEN_MAX;
        next = SMP_ASYNC_CLAIM(SMP_ASYNC_RESERVED, gen);

        if (__atomic_compare_exchange_n(claim, &cur, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (out_gen)
                *out_gen = gen;
            return 1;
        }
        /* cur was reloaded with the observed value; loop re-tests the state. */
    }
}

int smp_async_claim_arm(uint32_t *claim, uint32_t gen)
{
    uint32_t expect;

    if (!claim)
        return 0;

    /* RELEASE on success: everything the caller wrote to the payload while the
     * slot was RESERVED must be visible to the AP that observes BUSY. */
    expect = SMP_ASYNC_CLAIM(SMP_ASYNC_RESERVED, gen);
    return __atomic_compare_exchange_n(claim, &expect,
                                       SMP_ASYNC_CLAIM(SMP_ASYNC_BUSY, gen), 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
           ? 1 : 0;
}

int smp_async_claim_complete(uint32_t *claim, uint32_t gen)
{
    uint32_t expect;

    if (!claim)
        return 0;

    expect = SMP_ASYNC_CLAIM(SMP_ASYNC_BUSY, gen);
    return __atomic_compare_exchange_n(claim, &expect,
                                       SMP_ASYNC_CLAIM(SMP_ASYNC_IDLE, gen), 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
           ? 1 : 0;
}

void smp_async_claim_park(uint32_t *claim)
{
    uint32_t cur;

    if (!claim)
        return;

    cur = __atomic_load_n(claim, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t next = SMP_ASYNC_CLAIM(SMP_ASYNC_OFFLINE, SMP_ASYNC_GEN_OF(cur));

        if (cur == next)
            return;   /* already parked at this generation */
        if (__atomic_compare_exchange_n(claim, &cur, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }
}

void smp_async_claim_publish_idle(uint32_t *claim)
{
    uint32_t cur;

    if (!claim)
        return;

    cur = __atomic_load_n(claim, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t next;

        /* ONLY from OFFLINE. Republishing a RESERVED or BUSY slot as IDLE
         * would erase an in-flight worker's ownership and let the next group
         * dispatch onto a CPU still running the previous step. */
        if (SMP_ASYNC_STATE_OF(cur) != SMP_ASYNC_OFFLINE)
            return;

        next = SMP_ASYNC_CLAIM(SMP_ASYNC_IDLE, SMP_ASYNC_GEN_OF(cur));
        if (__atomic_compare_exchange_n(claim, &cur, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }
}

int smp_async_claim_is_dead(const uint32_t *claim, uint32_t gen)
{
    uint32_t w;

    if (!claim)
        return 0;

    w = __atomic_load_n(claim, __ATOMIC_ACQUIRE);
    return (SMP_ASYNC_STATE_OF(w) == SMP_ASYNC_OFFLINE &&
            SMP_ASYNC_GEN_OF(w) == (gen & SMP_ASYNC_GEN_MAX)) ? 1 : 0;
}

int smp_async_claim_is_busy(const uint32_t *claim, uint32_t *out_gen)
{
    uint32_t w;

    if (!claim)
        return 0;

    w = __atomic_load_n(claim, __ATOMIC_ACQUIRE);
    if (SMP_ASYNC_STATE_OF(w) != SMP_ASYNC_BUSY)
        return 0;
    if (out_gen)
        *out_gen = SMP_ASYNC_GEN_OF(w);
    return 1;
}

/* ---- Query API ---- */

uint32_t smp_cpu_count(void)
{
    uint32_t n = smp_mask_count(__atomic_load_n(&online_mask, __ATOMIC_ACQUIRE));
    /* The BSP is online before smp_early_bsp_init() has published anything
     * (Phase 0 code calls this), so the floor is 1 -- same guarantee the old
     * one-time snapshot gave. */
    return n > 0 ? n : 1;
}

uint32_t smp_cpu_present_count(void)
{
    uint32_t n = __atomic_load_n(&present_cpus, __ATOMIC_ACQUIRE);
    return n > 0 ? n : 1;
}

uint32_t smp_online_mask(void)
{
    return __atomic_load_n(&online_mask, __ATOMIC_ACQUIRE);
}

int smp_cpu_is_online(uint32_t cpu)
{
    return smp_mask_test(__atomic_load_n(&online_mask, __ATOMIC_ACQUIRE), cpu);
}

uint32_t smp_cpu_id(void)
{
    return smp_this_cpu()->cpu_id;
}

struct per_cpu_data *smp_this_cpu(void)
{
    struct per_cpu_data *pcpu;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(pcpu));
    /* If GS isn't set up yet, fall back to BSP */
    if (!pcpu)
        return &cpu_data[0];
    return pcpu;
}

struct per_cpu_data *smp_get_cpu(uint32_t cpu_id)
{
    if (cpu_id >= MAX_CPUS)
        return (struct per_cpu_data *)0;
    return &cpu_data[cpu_id];
}

/* OWNER TABLE FOR THE PANIC-SAFE ID SPACE: index = the 8-bit id, value = the
 * owning logical CPU index PLUS ONE, 0 = unclaimed.
 *
 * A TABLE RATHER THAN A SCAN, and a compare-exchange rather than check-then-act,
 * because AP bringup is NOT serialised the way an earlier version of this code
 * asserted. The BSP waits a bounded time for READY and then ABANDONS that AP and
 * sends the next SIPI (see the bringup loop), so a late AP can still be executing
 * ap_entry while its successor starts. Two APs reporting the same CPUID id could
 * therefore both scan, both find the id free, and both publish -- after which a
 * lookup resolves to whichever slot the scan reached first, and a fault on the
 * other one retracts and publishes completion into a CPU that is not it.
 *
 * The claim is for the slot's lifetime and is never released: the id space is a
 * hardware property, and a CPU that owned an id does not stop owning it. */
static volatile uint32_t s_panic_id_owner[CPU_PANIC_SAFE_ID_COUNT];

_Static_assert(MAX_CPUS < 0xFFFFFFFFu,
               "cpu index plus one must not overflow the owner encoding");

int smp_retract_may_clear_mask(uint32_t slot_panic_id_plus1,
                               uint32_t observed_panic_id)
{
    /* An unpublished slot encodes 0 and matches nothing, so it falls out here
     * without a special case: 0 can never equal a masked id plus one. */
    return slot_panic_id_plus1 ==
           (observed_panic_id & CPU_PANIC_SAFE_ID_MASK) + 1u;
}

int smp_publish_panic_safe_id(struct per_cpu_data *pcpu)
{
    if (!pcpu)
        return 0;

    /* Derived HERE, on the CPU being described, rather than passed in: the
     * whole guarantee is that the value came from this CPU's own CPUID, so a
     * caller cannot publish an identity it merely believes. */
    {
        uint32_t id    = cpu_panic_safe_apic_id() & CPU_PANIC_SAFE_ID_MASK;
        uint32_t want  = id + 1u;
        uint32_t mine  = pcpu->cpu_id + 1u;
        uint32_t owner = 0u;

        /* AMBIGUITY IS REFUSED RATHER THAN PUBLISHED. Two CPUs cannot report the
         * same CPUID leaf-1 initial apic id on any configuration this repo
         * supports -- cpu_security.h states outright that the 8-bit id aliases
         * only above 255 logical CPUs, and x2APIC systems that large are
         * unsupported repo-wide -- so this branch is a net for a broken or
         * lying platform, not an expected path.
         *
         * DECLINING TO PUBLISH IS NOT ON ITS OWN A SAFE OUTCOME: a lookup for
         * the duplicate id does not return NULL, it returns the CPU that DID
         * claim it. So an unpublished CPU that went on to run async work would,
         * on faulting, retract and publish completion into a LIVE CPU's
         * lifecycle fields and leave itself online. The refusal is half the fix;
         * the caller parking the AP is the other half, and that is why this
         * reports rather than failing quietly.
         *
         * AND THE CLAIM MUST BE ATOMIC, which a scan-then-store was not. An
         * earlier version argued a scan was sufficient because AP bringup is
         * serialised. IT IS NOT, on the path that matters: the BSP waits a
         * bounded time for READY and then ABANDONS that AP and sends the next
         * SIPI, so a late AP can still be executing ap_entry while its successor
         * starts. Two APs reporting the same id could both scan, both find it
         * free, and both publish. */
        /* ONE compare-exchange decides ownership of the id across ALL slots.
         * A CAS on this CPU's own field could not: the conflict is with a
         * DIFFERENT slot, which no operation on this one can observe. */
        if (!__atomic_compare_exchange_n(&s_panic_id_owner[id], &owner, mine, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (owner != mine) {
                klog(LOG_ERROR, "SMP",
                     "panic-safe id %u already owned by cpu %u -- cpu %u refused",
                     (uint64_t)id, (uint64_t)(owner - 1u),
                     (uint64_t)pcpu->cpu_id);
                return 0;
            }
            /* Already ours: publishing twice for the same CPU is idempotent. */
        }

        __atomic_store_n(&pcpu->panic_safe_id_plus1, want, __ATOMIC_RELEASE);
    }
    return 1;
}

struct per_cpu_data *smp_cpu_by_apic_id(uint32_t apic_id)
{
    uint32_t owner = __atomic_load_n(&s_panic_id_owner[apic_id &
                                                       CPU_PANIC_SAFE_ID_MASK],
                                     __ATOMIC_ACQUIRE);

    /* ONE INDEXED LOAD, into this file's own BSS. That is the whole value of
     * this function: it can answer however corrupt the executing CPU's GS is,
     * because it touches no per-CPU block to find one. It replaced a linear
     * scan over cpu_data[], which was both slower and unable to detect two
     * slots claiming the same id -- it simply returned whichever came first.
     *
     * KEYED ON THE PANIC-SAFE DOMAIN AND NOT ON lapic_id. Those are different
     * derivations -- CPUID leaf-1 initial apic id against the MADT/LAPIC
     * register id -- and cpu_security.h is explicit that a panic-safe id is
     * only ever compared with another panic-safe id. They agree on every
     * machine this repo supports, which is exactly what would make a
     * cross-domain compare fail silently and only on the firmware that remaps
     * them.
     *
     * 0 means unclaimed, so an id no CPU published resolves to NULL rather
     * than to slot 0. */
    if (owner == 0u)
        return (struct per_cpu_data *)0;
    return smp_get_cpu(owner - 1u);
}
