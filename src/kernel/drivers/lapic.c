/* ============================================================================
 * lapic.c -- Local APIC driver
 *
 * Initializes the BSP's (and later AP's) Local APIC for interrupt delivery.
 * Replaces the legacy 8259 PIC for EOI and adds IPI support for SMP.
 *
 * The LAPIC base address is discovered from the ACPI MADT (default
 * 0xFEE00000). All registers are used through an uncached mapping in
 * the kernel's MMIO window.
 *
 * Key operations:
 *   1. Enable LAPIC via Spurious Vector Register (SVR)
 *   2. Set Task Priority to 0 (accept all interrupts)
 *   3. Mask ALL LVT entries (following xv6 pattern)
 *   4. Provide EOI, IPI send, and LAPIC timer setup
 *
 * xv6 pattern: mask LINT0, LINT1, PCINT, Thermal; only enable Timer.
 * This avoids all PIC/ExtINT interference on VBox NEM and real hardware.
 * ============================================================================ */

#include "kernel/drivers/lapic.h"
#include "kernel/msr.h"
#include "kernel/timer.h"
#include "kernel/cpuid.h"
#include "kernel/time/mono_clock.h"
#include "kernel/smp.h"
#include "kernel/sched/irql.h"
#include "kernel/drivers/pit.h"
#include "kernel/idt.h"
#include "kernel/sched/task.h"
#include "kernel/acpi.h"
#include "kernel/klog.h"
#include "kernel/barrier.h"
#include "kernel/boot_info.h"
#include "kernel/mm/vmm.h"

/* ---- State ---- */

static volatile uint32_t *lapic_base = (volatile uint32_t *)0;
static int lapic_ready = 0;

/* ---- LVT registers not in header ---- */
#define LAPIC_REG_LVT_THERMAL  0x330
#define LAPIC_REG_LVT_PERF     0x340

/* ---- Internal helpers ---- */

static inline __attribute__((unused)) void outb_lapic(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline __attribute__((unused)) uint8_t inb_lapic(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* ---- Register access ---- */

uint32_t lapic_read(uint32_t reg)
{
    return lapic_base[reg / 4];
}

void lapic_write(uint32_t reg, uint32_t val)
{
    lapic_base[reg / 4] = val;
}

/* ---- Public API ---- */

void lapic_init(void)
{
    uint32_t base_addr;
    uint32_t ver;
    uint32_t max_lvt;

    base_addr = acpi_get_lapic_base();
    if (base_addr == 0) {
        klog(LOG_WARN, "lapic", "No LAPIC base -- staying with PIC");
        return;
    }

    /* LAPIC registers are device MMIO: UC mapping is mandatory (cached
     * access returns stale ISR/IRR state and breaks EOI on real HW) */
    lapic_base = (volatile uint32_t *)vmm_map_mmio_uc(base_addr, 4096);
    if (!lapic_base) {
        klog(LOG_ERROR, "lapic",
             "UC map of LAPIC at 0x%x failed -- staying with PIC",
             (uint64_t)base_addr);
        return;
    }
    klog(LOG_DEBUG, "lapic", "init: base=0x%x (UC-mapped)", (uint64_t)base_addr);

    /* Enable the APIC via the IA32_APIC_BASE MSR (set bit 11 = global enable)
     * This is required on some hardware before MMIO access works. */
    {
        uint64_t apic_base = msr_read(MSR_IA32_APIC_BASE);
        apic_base |= (1UL << 11);  /* global enable */
        msr_write(MSR_IA32_APIC_BASE, apic_base);
    }
    klog(LOG_DEBUG, "lapic", "init: MSR enabled");


    /* Set Spurious Vector Register: enable APIC + set spurious vector */
    lapic_write(LAPIC_REG_SVR,
                LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    /* Set Task Priority to 0 -- accept all interrupt priorities */
    lapic_write(LAPIC_REG_TPR, 0);

    /* Clear Error Status Register (write twice per Intel manual) */
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);
    klog(LOG_DEBUG, "lapic", "init: SVR/TPR/ESR done");

    /* ---- Mask ALL LVT entries (xv6 pattern) ----
     * This prevents any stray interrupts during the PIC->APIC transition.
     * Timer will be unmasked later by lapic_timer_init().
     * LINT0/LINT1/PCINT/Thermal must stay masked when using IOAPIC. */


    /* Mask Timer */
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_MASKED);

    /* Mask LINT0 -- NO ExtINT, just masked. Prevents PIC interference. */
    lapic_write(LAPIC_REG_LVT_LINT0, LVT_MASKED);

    /* Mask LINT1 -- NMI can be problematic; mask during transition */
    lapic_write(LAPIC_REG_LVT_LINT1, LVT_MASKED);

    /* Mask Error */
    lapic_write(LAPIC_REG_LVT_ERROR, LVT_MASKED);

    /* Read version to determine max LVT entries */
    ver = lapic_read(LAPIC_REG_VERSION);
    max_lvt = ((ver >> 16) & 0xFF) + 1;

    /* Mask Performance Counter and Thermal if they exist (maxLVT >= 5/6) */
    if (max_lvt >= 5) {
        lapic_write(LAPIC_REG_LVT_PERF, LVT_MASKED);
    }
    if (max_lvt >= 6) {
        lapic_write(LAPIC_REG_LVT_THERMAL, LVT_MASKED);
    }
    klog(LOG_DEBUG, "lapic", "init: LVT masked (maxLVT=%u)", (uint64_t)max_lvt);

    /* Send EOI to clear any pending interrupts from init */
    lapic_write(LAPIC_REG_EOI, 0);

    /* Enable error vector now (after masking everything else). Central registry
     * vector (vectors.h) -- distinct from the 0xFE TLB-shootdown IPI it used to
     * alias as a raw literal. */
    lapic_write(LAPIC_REG_LVT_ERROR, VECTOR_LAPIC_ERROR);

    /* Final EOI */
    lapic_write(LAPIC_REG_EOI, 0);

    lapic_ready = 1;

    klog(LOG_INFO, "lapic",
         "LAPIC enabled: base=0x%x, ID=%u, ver=0x%x, maxLVT=%u",
         (uint64_t)base_addr,
         (uint64_t)((lapic_read(LAPIC_REG_ID) >> 24) & 0xFF),
         (uint64_t)(ver & 0xFF),
         (uint64_t)max_lvt);

}

void lapic_init_ap(void)
{
    if (!lapic_base)
        return;

    /* Enable LAPIC via SVR */
    lapic_write(LAPIC_REG_SVR,
                LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    /* Accept all interrupts */
    lapic_write(LAPIC_REG_TPR, 0);

    /* Clear ESR */
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);

    /* Mask ALL LVT entries on AP (xv6 pattern) */
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT0, LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_ERROR, LVT_MASKED);

    {
        uint32_t ver = lapic_read(LAPIC_REG_VERSION);
        uint32_t max_lvt = ((ver >> 16) & 0xFF) + 1;
        if (max_lvt >= 5)
            lapic_write(LAPIC_REG_LVT_PERF, LVT_MASKED);
        if (max_lvt >= 6)
            lapic_write(LAPIC_REG_LVT_THERMAL, LVT_MASKED);
    }

    /* Error vector (central registry; was a raw 0xFE aliasing TLB shootdown) */
    lapic_write(LAPIC_REG_LVT_ERROR, VECTOR_LAPIC_ERROR);

    /* Clear pending */
    lapic_write(LAPIC_REG_EOI, 0);
}

void lapic_eoi(void)
{
    if (lapic_base)
        lapic_write(LAPIC_REG_EOI, 0);
}

void lapic_accept_pic(void)
{
    if (lapic_base)
        lapic_write(LAPIC_REG_LVT_LINT0, 0x700);    /* ExtINT, not masked */
}

uint32_t lapic_id(void)
{
    if (!lapic_base)
        return 0;
    return (lapic_read(LAPIC_REG_ID) >> 24) & 0xFF;
}

int lapic_available(void)
{
    return lapic_ready;
}

/* ---- IPI ---- */

/* Wait for the ICR delivery status bit to clear (with timeout for WHPX) */
static void ipi_wait_delivery(void)
{
    /* ICR low bit 12 = delivery status: 0=idle, 1=pending */
    uint32_t timeout = 1000000;
    while ((lapic_read(LAPIC_REG_ICR_LO) & (1 << 12)) && timeout--)
        barrier();
}

/* Serialize the ICR HI/LO programming pair against timer-ISR re-entry
 * (TODO-09-boot S10). The CR-pin verify-IPI broadcast fires from the timer ISR;
 * if it preempted a thread-context sender between its ICR_HI and ICR_LO writes
 * it would clobber ICR_HI and the resumed sender's ICR_LO would target the
 * wrong CPU. Disabling local interrupts across the wait + HI + LO write makes
 * the sequence atomic vs the ISR. (The ISR sender already runs with IF=0; the
 * save/restore is a no-op there.) */
static inline uint64_t lapic_irq_save(void)
{
    uint64_t f;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void lapic_irq_restore(uint64_t f)
{
    __asm__ volatile ("pushq %0; popfq" :: "r"(f) : "memory", "cc");
}

void lapic_send_ipi(uint8_t target_apic_id, uint8_t vector)
{
    uint64_t flags;

    if (!lapic_base)
        return;

    flags = lapic_irq_save();
    ipi_wait_delivery();

    /* Set target APIC ID in ICR high (bits 24-31) */
    lapic_write(LAPIC_REG_ICR_HI,
                (uint32_t)target_apic_id << 24);

    /* Send: fixed delivery, edge-triggered, assert, dest field */
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_FIXED | ICR_DEST_FIELD |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                (uint32_t)vector);
    lapic_irq_restore(flags);
}

/* ISR-safe IPI send: a SINGLE delivery-status check, never the spin loop.
 * Returns 1 if the IPI was written, 0 if a prior IPI is still pending (the
 * caller may retry on a later tick). For periodic/best-effort broadcasters
 * (the CR-pin verify-IPI, TODO-09-boot S10) that run in the timer ISR and must
 * not busy-wait there. The IRQ-save makes the check+HI+LO atomic vs any other
 * ICR writer regardless of calling context. */
int lapic_send_ipi_nowait(uint8_t target_apic_id, uint8_t vector)
{
    uint64_t flags;

    if (!lapic_base)
        return 0;

    flags = lapic_irq_save();
    if (lapic_read(LAPIC_REG_ICR_LO) & (1 << 12)) {
        lapic_irq_restore(flags);
        return 0;  /* delivery pending -- skip this round rather than spin in the ISR */
    }

    lapic_write(LAPIC_REG_ICR_HI, (uint32_t)target_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_FIXED | ICR_DEST_FIELD |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                (uint32_t)vector);
    lapic_irq_restore(flags);
    return 1;
}

void lapic_send_ipi_all_but_self(uint8_t vector)
{
    uint64_t flags;

    if (!lapic_base)
        return;

    flags = lapic_irq_save();
    ipi_wait_delivery();

    /* Shorthand: all-but-self, no need to set destination */
    lapic_write(LAPIC_REG_ICR_HI, 0);
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_FIXED | ICR_DEST_ALL_BUT_SELF |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                (uint32_t)vector);
    lapic_irq_restore(flags);
}

void lapic_send_nmi(uint8_t target_apic_id)
{
    uint64_t flags;

    if (!lapic_base)
        return;

    flags = lapic_irq_save();
    ipi_wait_delivery();
    lapic_write(LAPIC_REG_ICR_HI, (uint32_t)target_apic_id << 24);
    /* Intel SDM Vol. 3A 11.6.1: NMI delivery is edge-triggered and the
     * vector field is ignored. */
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_NMI | ICR_DEST_FIELD |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE);
    lapic_irq_restore(flags);
}

/* Wait for the ICR to go idle, until `wait` is over. 0 when
 * it did, -1 when a delivery was still pending: the caller must not write it. */
static int ipi_idle_by(smp_wait_t *wait)
{
    while (lapic_read(LAPIC_REG_ICR_LO) & (1 << 12)) {
        if (smp_wait_over(wait))
            return -1;
        __asm__ volatile("pause");
    }
    return 0;
}

int lapic_send_init(uint8_t target_apic_id, struct smp_wait *wait)
{
    if (!lapic_base || ipi_idle_by(wait) != 0)
        return -1;

    /* INIT IPI: level-triggered, assert */
    lapic_write(LAPIC_REG_ICR_HI,
                (uint32_t)target_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_INIT | ICR_DEST_FIELD |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL);

    if (ipi_idle_by(wait) != 0)
        return -1;

    /* De-assert INIT */
    lapic_write(LAPIC_REG_ICR_HI,
                (uint32_t)target_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_INIT | ICR_DEST_FIELD |
                ICR_LEVEL_DEASSERT | ICR_TRIGGER_LEVEL);
    return 0;
}

int lapic_send_sipi(uint8_t target_apic_id, uint8_t vector_page, struct smp_wait *wait)
{
    if (!lapic_base || ipi_idle_by(wait) != 0)
        return -1;

    /* SIPI: startup vector = page number (phys addr = vector_page * 0x1000) */
    lapic_write(LAPIC_REG_ICR_HI,
                (uint32_t)target_apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO,
                ICR_STARTUP | ICR_DEST_FIELD |
                ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                (uint32_t)vector_page);
    return 0;
}

/* ---- LAPIC Timer ---- */

/* Calibrated ticks per millisecond (0 = uncalibrated / fallback) */
static uint32_t cal_ticks_per_ms = 0;

/* One-shot timer event armed (tickless-idle enabler): the timer ISR
 * auto-restores periodic mode when the one-shot fires so the scheduler
 * heartbeat can never silently stop (the future idle governor owns true
 * tickless policy). ISR + arm path both touch it: atomic accesses. */
static volatile uint32_t s_oneshot_armed;

/* The roadmap section "Accurate Timer Calibration" has the table of the faults
 * this survives. A reading covers CAL_MS, and up to CAL_MOST_MS while its open
 * ends are over one CAL_OPEN-th of it, which puts its rate within half of that,
 * 0.8%. With any CAL_READINGS / 2 of the readings wrong the median still lies
 * between two right ones. */
#define CAL_MS          3u
#define CAL_MOST_MS     25u
#define CAL_VOID_MS     10000u
#define CAL_READINGS    5u
#define CAL_TRIES       16u
#define CAL_OPEN        64u
#define CAL_REF_HZ_MIN  1000000ull
#define CAL_REF_HZ_MAX  4000000000ull   /* a 32-bit count times it fits 64 bits */
/* The TSC runs somewhere between these. A loader rate outside them is refused. */
#define CAL_TSC_HZ_MIN  100000000ull
#define CAL_TSC_HZ_MAX  10000000000ull

/* Plausibility bounds for a LAPIC timer rate, applied to EVERY tier
 * before it can mark calibration successful: firmware/hypervisor leaves
 * are untrusted input, and a wild value (0, or one that overflows the
 * 32-bit initial count when scaled) skews or storms the scheduler tick.
 * 1 MHz floor (slowest plausible crystal) through 10 GHz ceiling. */
#define CAL_TICKS_PER_MS_MIN  1000u
#define CAL_TICKS_PER_MS_MAX  10000000u
static int cal_value_plausible(uint32_t ticks_per_ms)
{
    return ticks_per_ms >= CAL_TICKS_PER_MS_MIN &&
           ticks_per_ms <= CAL_TICKS_PER_MS_MAX;
}

/* ---- MSR / CPUID helpers for calibration ---- */

/* cal_rdmsr replaced by msr_read() from kernel/msr.h */
#define cal_rdmsr(idx) msr_read(idx)

static inline uint64_t cal_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void cal_cpuid(uint32_t leaf,
                              uint32_t *eax, uint32_t *ebx,
                              uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile("cpuid"
        : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
        : "a"(leaf));
}

/* ---- Tier 1: Architectural Fast-Path (Zero Delay, No PIT) ---- */

#include "kernel/cpuid_platform.h"

/* Hyper-V: MSR 0x40000023 (HV_X64_MSR_APIC_FREQUENCY)
 * Returns exact LAPIC frequency in Hz -- 0ns latency, no hardware probing.
 * Availability is advertised by CPUID 0x40000003 EAX bit 11
 * (AccessFrequencyMsrs); platform_detect() decodes that into
 * HV_FLAG_APIC_FREQ_MSR. A constrained Hyper-V partition can omit the MSR,
 * so we gate on the flag AND fall through msr_try_read() per the
 * kernel-code-quality Gate 6 rule. */
#define HV_MSR_APIC_FREQUENCY  0x40000023

#include "kernel/boot_info.h"
#include "kernel/boot_init.h"
#include "kernel/msr.h"

static int cal_try_hyperv_msr(void)
{
    uint64_t freq;

    if (platform_get() != PLATFORM_HYPERV)
        return 0;
    if (!(g_boot_info.hv_flags & HV_FLAG_APIC_FREQ_MSR))
        return 0;

    if (msr_try_read(HV_MSR_APIC_FREQUENCY, &freq) != 0)
        return 0;
    if (freq == 0 || freq > 0xFFFFFFFFULL)
        return 0;

    cal_ticks_per_ms = (uint32_t)(freq / 1000);
    if (!cal_value_plausible(cal_ticks_per_ms)) {
        cal_ticks_per_ms = 0;
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 1: Hyper-V MSR 0x40000023 -> %u ticks/ms (%u MHz bus)",
         (uint64_t)cal_ticks_per_ms,
         (uint64_t)(cal_ticks_per_ms / 1000));
    return 1;
}

/* VMware / KVM: CPUID leaf 0x40000010
 * EBX = virtual APIC bus frequency in kHz -- already ticks/ms! */
static int cal_try_vmware_cpuid(void)
{
    uint32_t eax, ebx, ecx, edx;
    platform_id_t plat = platform_get();

    if (plat != PLATFORM_VMWARE && plat != PLATFORM_QEMU_KVM)
        return 0;

    /* Capability gate: platform_detect() sets HV_FLAG_APIC_FREQ_MSR only
     * after probing max_leaf >= 0x40000010 with nonzero EBX. Reading the
     * leaf without that gate would trust garbage on hypervisors that cap
     * the leaf range below 0x40000010 (most KVM configs). */
    if (!(g_boot_info.hv_flags & HV_FLAG_APIC_FREQ_MSR))
        return 0;

    cal_cpuid(0x40000010, &eax, &ebx, &ecx, &edx);
    if (ebx == 0)
        return 0;

    cal_ticks_per_ms = ebx;  /* kHz = ticks per ms */
    if (!cal_value_plausible(cal_ticks_per_ms)) {
        cal_ticks_per_ms = 0;
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 1: %s CPUID 0x40000010 -> %u ticks/ms (%u MHz bus)",
         platform_name(),
         (uint64_t)cal_ticks_per_ms,
         (uint64_t)(cal_ticks_per_ms / 1000));
    return 1;
}

/* Intel CPUID leaf 0x15: Time Stamp Counter / Core Crystal Clock
 *   EAX = denominator (TSC / crystal ratio)
 *   EBX = numerator   (TSC / crystal ratio)
 *   ECX = crystal frequency in Hz (0 on some CPUs -> no rate from here)
 *
 * TSC freq = ECX * EBX / EAX; the LAPIC timer runs at the crystal's ECX. */
static int cal_try_cpuid_15h(void)
{
    uint32_t eax, ebx, ecx, edx;
    uint32_t max_leaf;
    uint64_t crystal_hz;
    uint64_t tsc_freq;

    /* Check max CPUID leaf */
    /* A hypervisor's LAPIC timer runs at a rate of its own (KVM: 1 GHz), not at
     * the crystal rate it passes on. */
    if (platform_get() != PLATFORM_BARE_METAL)
        return 0;

    cal_cpuid(0x00, &max_leaf, &ebx, &ecx, &edx);
    if (max_leaf < 0x15)
        return 0;

    cal_cpuid(0x15, &eax, &ebx, &ecx, &edx);
    if (eax == 0 || ebx == 0)
        return 0;

    crystal_hz = ecx;

    /* Some CPUs leave the crystal rate out. The base frequency of leaf 0x16 only
     * comes near it, so the measured tiers take over. */
    if (crystal_hz == 0)
        return 0;

    /* SDM: the APIC timer is clocked at the CORE CRYSTAL frequency, not
     * the TSC frequency (TSC = crystal * EBX/EAX runs ~100x faster on
     * Skylake+). Storing the TSC rate here would program a wildly fast
     * scheduler tick on bare metal. The ratio is validated above only
     * to confirm the leaf is populated. */
    tsc_freq = crystal_hz * ebx / eax;
    if (tsc_freq == 0)
        return 0;

    cal_ticks_per_ms = (uint32_t)(crystal_hz / 1000);
    if (!cal_value_plausible(cal_ticks_per_ms)) {
        cal_ticks_per_ms = 0;
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 1: CPUID 0x15 -> %u ticks/ms (crystal=%u Hz, TSC ratio=%u/%u)",
         (uint64_t)cal_ticks_per_ms,
         crystal_hz,
         (uint64_t)ebx, (uint64_t)eax);
    return 1;
}

/* ---- Tier 2: Modern Hardware Timers (15 ms, No PIT) ---- */

#include "kernel/acpi.h"
#include "kernel/boot_init.h"
#include "kernel/drivers/hpet.h"

/* The reference's last value and how many reads in a row gave it, through every
 * reading of one calibration: slow registers would hide a dead one otherwise. */
struct cal_seen {
    uint64_t last;
    uint32_t same;
    int      dead;
};

static uint64_t cal_ref(const struct lapic_cal_source *src, struct cal_seen *seen)
{
    uint64_t now = src->ref(src->ctx);

    seen->same = now == seen->last ? seen->same + 1u : 1u;
    seen->last = now;
    seen->dead |= seen->same >= COUNTER_STILL_READS;
    return now;
}

/* One reading of the LAPIC timer against a reference counter. Every read of the
 * LAPIC lies between two of the reference, so a pause of the host widens a
 * reading and never falsifies it: dividing by the time asked for once gave a
 * timer five times its rate (2026-12-26).
 *
 * The TSC only has to run within its bounds: at its slowest it still shows that
 * the reference may have wrapped, and such a reading is void.
 * Returns 0 for a void reading, -1 for a reference that stands still. */
static int cal_read_once(const struct lapic_cal_source *src, struct cal_seen *seen, uint32_t *rate)
{
    uint64_t mask = src->ref_mask, wrap_ms = mask / (src->ref_hz / 1000u);
    uint64_t r0a, r0b, ra, rb, passed, gap0, gap, mid2, hz;
    uint32_t c0, c;

    if (src->wrapped || wrap_ms > CAL_VOID_MS)
        wrap_ms = CAL_VOID_MS;
    r0a = cal_ref(src, seen);
    c0  = src->count(src->ctx);
    r0b = rb = cal_ref(src, seen);
    gap0 = (r0b - r0a) & mask;
    for (;;) {
        ra = rb;
        c  = src->count(src->ctx);
        rb = cal_ref(src, seen);
        if (seen->dead)
            return -1;
        if (src->cycles && src->cycles(src->ctx) / (CAL_TSC_HZ_MIN / 1000u) >= wrap_ms)
            return 0;
        passed = (ra - r0b) & mask;
        gap    = (rb - ra) & mask;
        /* Over half its range on is a step back. */
        if (gap0 > mask / 2u || gap > mask / 2u || passed > mask / 2u)
            return 0;
        if (passed >= src->ref_hz * CAL_MS / 1000u && gap0 + gap <= passed / CAL_OPEN)
            break;
        if (passed >= src->ref_hz * CAL_MOST_MS / 1000u)
            return 0;
    }
    if (src->wrapped && src->wrapped(src->ctx))
        return 0;
    if (passed > ~0ull / 2000u || c == 0 || c >= c0)
        return 0;                           /* the LAPIC count ran out */
    /* From the middle of one gap to the middle of the other, twice. */
    mid2 = ((ra - r0a) & mask) + ((rb - r0b) & mask);
    hz = (uint64_t)(c0 - c) * src->ref_hz / (mid2 * 500u);
    if (hz > CAL_TICKS_PER_MS_MAX || !cal_value_plausible((uint32_t)hz))
        return 0;
    *rate = (uint32_t)hz;
    return 1;
}

uint32_t lapic_cal_rate(struct lapic_cal_source *src)
{
    uint32_t sorted[CAL_READINGS], n = 0, try, i;
    struct cal_seen seen = { 0, 0, 0 };

    src->dead = 0;
    if (src->ref_hz < CAL_REF_HZ_MIN || src->ref_hz > CAL_REF_HZ_MAX)
        return 0;
    for (try = 0; try < CAL_TRIES && n < CAL_READINGS; try++) {
        uint32_t rate = 0;
        int got = src->restart(src->ctx) ? cal_read_once(src, &seen, &rate) : -1;

        if (got < 0) {
            src->dead = 1;
            return 0;
        }
        if (got == 0)
            continue;
        for (i = n++; i > 0 && sorted[i - 1u] > rate; i--)
            sorted[i] = sorted[i - 1u];
        sorted[i] = rate;
    }
    return n == CAL_READINGS ? sorted[CAL_READINGS / 2u] : 0;
}

/* The TSC when the reading in progress began. Only the boot CPU calibrates,
 * before the others start. */
static uint64_t s_cal_start;

/* The loader's rate is advisory: outside the range it promises it is unknown. */
static uint64_t cal_loader_tsc_hz(void)
{
    uint64_t f = g_boot_info.timing.tsc_freq;

    return f >= CAL_TSC_HZ_MIN && f <= CAL_TSC_HZ_MAX ? f : 0;
}

static uint64_t cal_lapic_cycles(void *ctx)
{
    (void)ctx;
    return cal_rdtsc() - s_cal_start;
}

/* The real LAPIC timer: one-shot, masked, from the top. */
static int cal_lapic_start(void *ctx)
{
    (void)ctx;
    lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_MASKED | LVT_TIMER_ONESHOT | 0xFF);
    lapic_write(LAPIC_REG_TIMER_ICR, 0xFFFFFFFF);
    return 1;
}

static int cal_lapic_restart(void *ctx)
{
    s_cal_start = cal_rdtsc();
    return cal_lapic_start(ctx);
}

static uint32_t cal_lapic_count(void *ctx)
{
    (void)ctx;
    return lapic_read(LAPIC_REG_TIMER_CCR);
}

void lapic_cal_use_timer(struct lapic_cal_source *src, int ref_is_tsc)
{
    src->count = cal_lapic_count;
    /* As the reference, the TSC is read by nothing else: a read that is not
     * counted would hide how long it holds its value. */
    src->cycles = ref_is_tsc ? (uint64_t (*)(void *))0 : cal_lapic_cycles;
    if (!src->restart)
        src->restart = ref_is_tsc ? cal_lapic_start : cal_lapic_restart;
}

/* Measure with `src`, whose reference the caller filled in, and store the rate;
 * 0 when there is none. `clock` is the clock the reference is, if it is one:
 * one refused before is not read, and one that stands still is refused. */
static int cal_measure(struct lapic_cal_source src, uint32_t clock)
{
    cal_ticks_per_ms = 0;
    if (mono_clock_source_stopped(clock))
        return 0;
    lapic_cal_use_timer(&src, clock == MONO_SRC_TSC);
    cal_ticks_per_ms = lapic_cal_rate(&src);
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_MASKED);
    if (src.dead)
        mono_clock_refuse(clock);
    return cal_ticks_per_ms != 0;
}

struct lapic_cal_source lapic_cal_hpet(void)
{
    struct lapic_cal_source src = {
        .ref = hpet_device_count, .ref_hz = hpet_frequency_hz(), .ref_mask = hpet_counter_mask(),
    };

    return src;
}

static int cal_try_hpet(void)
{
    struct lapic_cal_source src = lapic_cal_hpet();

    if (!hpet_available())
        return 0;
    if (!cal_measure(src, MONO_SRC_HPET)) {
        klog(LOG_WARN, "lapic", "Tier 2: HPET gave no LAPIC rate");
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 2: HPET calibration -> %u ticks/ms (%u MHz bus, HPET %u MHz)",
         (uint64_t)cal_ticks_per_ms,
         (uint64_t)(cal_ticks_per_ms / 1000),
         src.ref_hz / 1000000u);
    return 1;
}

/* ACPI PM Timer frequency + 24-bit mask are canonical in mono_clock.h
 * (PMTMR_FREQ_HZ / PMTMR_24BIT_MASK); do not redefine here. */

/* The median of three reads drops a bad latch. */
static uint64_t cal_pmtimer_read(void *ctx)
{
    (void)ctx;
    return acpi_pmtimer_read_value();
}

/* PM Timer-based calibration. The PM Timer is an I/O port, NOT PIT hardware --
 * it works even when the 8254 PIT is absent (Hyper-V Gen 2, HW-reduced ACPI). */
static int cal_try_pmtimer(void)
{
    uint16_t port = acpi_get_pmtimer_port();
    int is_32bit = acpi_pmtimer_is_32bit();
    struct lapic_cal_source src = {
        .ref = cal_pmtimer_read, .ref_hz = PMTMR_FREQ_HZ,
        .ref_mask = is_32bit ? 0xFFFFFFFFull : PMTMR_24BIT_MASK,
    };

    if (port == 0)
        return 0;
    if (!cal_measure(src, MONO_SRC_PMTMR)) {
        klog(LOG_WARN, "lapic", "Tier 2: PM Timer gave no LAPIC rate");
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 2: PM Timer calibration -> %u ticks/ms (%u MHz bus, port=0x%x %s)",
         (uint64_t)cal_ticks_per_ms,
         (uint64_t)(cal_ticks_per_ms / 1000),
         (uint64_t)port,
         is_32bit ? "32-bit" : "24-bit");
    return 1;
}

static uint32_t cal_lapic_read(void)
{
    return lapic_read(LAPIC_REG_TIMER_CCR);
}

static int cal_lapic_counts(void)
{
    int ok;

    (void)cal_lapic_restart((void *)0);
    ok = counter_advances(cal_lapic_read);
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_MASKED);
    if (!ok)
        klog(LOG_WARN, "lapic", "Tier 1: the LAPIC timer stands still, its rate is not used");
    return ok;
}

/* Forward declaration -- defined below after PIT I/O helpers */
static int cal_try_pit(void);

/* ---- Calibration Waterfall ----
 * THE single calibration entry point.  Cascades through 3 tiers:
 *   Tier 1: MSR/CPUID  (instant, no PIT)
 *   Tier 2: HPET / PM Timer (~15ms, no PIT)
 *   Tier 3: PIT channel 2 (~15ms, legacy only)
 * With no rate from any, timer_hal_init() decides.
 */
/* 1 = the frequency was measured or declared. */
static int cal_succeeded = 0;

int lapic_timer_calibrated(void)
{
    return cal_succeeded;
}

void lapic_timer_calibrate(void)
{
    cal_succeeded = 0;

    if (!lapic_base)
        return;

    /* Tier 1: Instant frequency from MSR/CPUID, for a timer that is seen to run */
    if ((cal_try_hyperv_msr() || cal_try_vmware_cpuid() || cal_try_cpuid_15h()) && cal_lapic_counts()) {
        klog(LOG_INFO, "lapic",
             "Calibration: Tier 1 succeeded -- no PIT/HPET needed");
        cal_succeeded = 1;
        return;
    }

    /* Tier 2: Modern hardware timers (HPET -> PM Timer) */
    if (cal_try_hpet()) {
        klog(LOG_INFO, "lapic",
             "Calibration: Tier 2 succeeded -- HPET (UC mapped)");
        cal_succeeded = 1;
        return;
    }
    if (cal_try_pmtimer()) {
        klog(LOG_INFO, "lapic",
             "Calibration: Tier 2 succeeded -- no PIT needed");
        cal_succeeded = 1;
        return;
    }

    /* Tier 3: Legacy PIT (only if PCAT_COMPAT=1 && !HW_REDUCED) */
    if (cal_try_pit()) {
        klog(LOG_INFO, "lapic",
             "Calibration: Tier 3 succeeded -- PIT channel 2");
        cal_succeeded = 1;
        return;
    }

    /* All tiers failed -- cal_ticks_per_ms stays 0 per the header
     * contract (consumers like mono_clock gate on ticks_per_ms > 0; a
     * stored estimate would masquerade as a real calibration). The
     * timer HAL halts or falls back to the PIT on !cal_succeeded. */
    cal_ticks_per_ms = 0;
    klog(LOG_WARN, "lapic",
         "All calibration tiers failed -- LAPIC timer rate unknown");
}

/* PIT base frequency (Hz) -- the 8254 oscillator runs at this exact rate */
#define PIT_OSC_FREQ  1193182

/* Inline port I/O for calibration code */
static inline void cal_outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t cal_inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* Tier 3: PIT channel 2 calibration (legacy fallback).
 *
 * SAFETY: Only touches PIT ports if BOTH:
 *   1. acpi_pcat_compat() == 1  (MADT says PIC/PIT/RTC exist)
 *   2. acpi_hw_reduced() == 0   (FADT does NOT set HW_REDUCED_ACPI)
 *
 * Each reading starts channel 2 on a full 16-bit count (mode 0) and reads it by
 * latching. Its output, bit 5 of port 0x61, goes high at the first wrap after
 * 54.9 ms and stays there, so a pause that hid one shows with no other clock.
 * A port that never counts (VBox NEM, some Hyper-V configs) gives no rate. */
static uint64_t cal_pit_read(void *ctx)
{
    uint32_t lo, hi;

    (void)ctx;
    cal_outb(0x43, 0x80);                   /* latch channel 2 */
    lo = cal_inb(0x42);
    hi = cal_inb(0x42);
    return 0x10000u - ((hi << 8) | lo);     /* it counts down */
}

static int cal_pit_wrapped(void *ctx)
{
    (void)ctx;
    return (cal_inb(0x61) & 0x20) != 0;
}

static uint8_t cal_pit_status(void)
{
    cal_outb(0x43, 0xE8);                   /* read back the status of channel 2 */
    return cal_inb(0x42);
}

int lapic_cal_pit_loaded(uint8_t (*status)(void))
{
    uint32_t i;

    for (i = 0; i < COUNTER_STILL_READS; i++)
        if (!(status() & 0x40))             /* NULL COUNT */
            return 1;
    return 0;
}

static int cal_pit_restart(void *ctx)
{
    cal_outb(0x43, 0xB0);  /* 10110000: ch2, lobyte/hibyte, mode 0, binary */
    cal_outb(0x42, 0);     /* 0 = 65536 counts */
    cal_outb(0x42, 0);
    /* The count loads on the next clock; until then a latch gives the old one. */
    return lapic_cal_pit_loaded(cal_pit_status) && cal_lapic_restart(ctx);
}

static int cal_try_pit(void)
{
    struct lapic_cal_source src = {
        .restart = cal_pit_restart, .ref = cal_pit_read, .wrapped = cal_pit_wrapped,
        .ref_hz = PIT_OSC_FREQ, .ref_mask = 0xFFFFu,
    };
    uint8_t gate;
    int ok;

    /* Safety guard: never touch PIT ports on PIT-less platforms */
    if (!acpi_pcat_compat() || acpi_hw_reduced())
        return 0;

    /* Speaker output off (bit 1), gate on (bit 0) */
    gate = (uint8_t)((cal_inb(0x61) & 0xFC) | 0x01);
    cal_outb(0x61, gate);
    ok = cal_measure(src, MONO_SRC_NONE);
    cal_outb(0x61, gate & (uint8_t)~0x01);
    if (!ok) {
        klog(LOG_WARN, "lapic", "Tier 3: PIT gave no LAPIC rate");
        return 0;
    }
    klog(LOG_INFO, "lapic",
         "Tier 3: PIT ch2 calibration -> %u ticks/ms (%u MHz bus)",
         (uint64_t)cal_ticks_per_ms,
         (uint64_t)(cal_ticks_per_ms / 1000));
    return 1;
}

/* A quarter of the TSC, so that a 10 GHz one is within CAL_REF_HZ_MAX. */
static uint64_t cal_tsc_read(void *ctx)
{
    (void)ctx;
    return cal_rdtsc() >> 2;
}

int lapic_timer_calibrate_tsc(void)
{
    struct lapic_cal_source src = {
        .ref = cal_tsc_read, .ref_hz = cal_loader_tsc_hz() / 4u, .ref_mask = ~0ull >> 2,
    };

    if (!lapic_base || !cal_measure(src, MONO_SRC_TSC))
        return 0;
    cal_succeeded = 1;
    klog(LOG_WARN, "lapic",
         "Last resort: %u ticks/ms by the TSC at the loader's %u MHz; the tick may run slow",
         (uint64_t)cal_ticks_per_ms, src.ref_hz * 4u / 1000000u);
    return 1;
}

uint32_t lapic_timer_ticks_per_ms(void)
{
    return cal_ticks_per_ms;
}

/* ---- LAPIC timer driver (UTS backend) ---- */

static volatile uint64_t lapic_tick_count = 0;
static uint32_t          lapic_timer_hz   = 0;

static uint64_t lapic_get_ticks(void)
{
    return lapic_tick_count;
}

static void lapic_sleep_ms(uint32_t ms)
{
    uint64_t ticks;

    if (lapic_timer_hz == 0)
        return;
    /* Ceiling conversion with a 1-tick floor: at 100 Hz a 1-9 ms sleep
     * would otherwise truncate to ZERO ticks and return immediately,
     * collapsing driver polling loops (NVMe waits sleep_ms(1) per
     * iteration) into tight spins that exhaust their timeouts early. */
    ticks = ((uint64_t)ms * lapic_timer_hz + 999) / 1000;
    if (ticks == 0)
        ticks = 1;
    {
        uint64_t target = lapic_tick_count + ticks;
        while (lapic_tick_count < target)
            __asm__ volatile("hlt");
    }
}

static uint32_t lapic_get_freq(void)
{
    return lapic_timer_hz;
}

static void lapic_init_wrapper(uint32_t hz)
{
    lapic_timer_init(hz);
}

static inline uint64_t lapic_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Pure conversion helpers (testable without touching hardware) */
uint64_t lapic_oneshot_ns_to_tsc(uint64_t delta_ns, uint64_t freq_hz)
{
    /* Split multiply-divide: delta * freq overflows u64 after a few
     * seconds at GHz rates, and 128-bit division has no freestanding
     * runtime. (delta % 1e9) < 1e9 keeps the partial product in range. */
    return (delta_ns / 1000000000ULL) * freq_hz
         + ((delta_ns % 1000000000ULL) * freq_hz) / 1000000000ULL;
}

uint64_t lapic_oneshot_ns_to_ticks(uint64_t delta_ns, uint32_t ticks_per_ms)
{
    return (delta_ns / 1000000ULL) * ticks_per_ms
         + ((delta_ns % 1000000ULL) * ticks_per_ms) / 1000000ULL;
}

static int lapic_timer_arm_oneshot(uint64_t deadline_mono_ns)
{
    uint64_t now, delta;

    if (!lapic_base || lapic_timer_hz == 0)
        return -1;

    /* BSP-only: the periodic heartbeat is a BSP-global design (AP LVT
     * timers are masked) and arming an AP's local timer would create
     * cross-CPU delivery/restore races. Per-CPU one-shot arrives with
     * the per-CPU run-queue work. */
    {
        struct per_cpu_data *me = smp_this_cpu();
        if (me && me->cpu_id != 0)
            return -1;
    }

    now = mono_ns();
    /* Past deadlines fire as soon as possible */
    delta = (deadline_mono_ns > now) ? (deadline_mono_ns - now) : 0;

    /* Preferred: TSC-deadline mode (CPUID-gated; needs the invariant-TSC
     * frequency for the ns -> TSC conversion). 128-bit multiply: a u64
     * delta_ns * 4 GHz overflows 64 bits after ~4.6 seconds. */
    if (cpu_has(CPU_FEATURE_TSC_DL) && cpu_has(CPU_FEATURE_TSC_INV)) {
        extern uint64_t boot_timing_tsc_freq(void);
        uint64_t freq = boot_timing_tsc_freq();
        if (freq > 0) {
            uint64_t delta_tsc = lapic_oneshot_ns_to_tsc(delta, freq);
            uint64_t target = lapic_rdtsc() + (delta_tsc ? delta_tsc : 1);
            __atomic_store_n(&s_oneshot_armed, 1, __ATOMIC_RELEASE);
            lapic_write(LAPIC_REG_LVT_TIMER,
                        LVT_TIMER_TSC_DEADLINE | LAPIC_TIMER_VECTOR);
            /* SDM: serialize between the LVT mode change and the
             * deadline MSR write, or the wrmsr can be ignored */
            __asm__ volatile("mfence" ::: "memory");
            msr_write(MSR_IA32_TSC_DEADLINE, target);
            return 0;
        }
    }

    /* Fallback: LVT one-shot mode from the calibrated bus frequency */
    if (cal_ticks_per_ms == 0)
        return -1;
    {
        uint64_t ticks = lapic_oneshot_ns_to_ticks(delta, cal_ticks_per_ms);
        if (ticks == 0)
            ticks = 1;
        if (ticks > 0xFFFFFFFFULL)
            return -1;   /* beyond the 32-bit initial-count range */
        __atomic_store_n(&s_oneshot_armed, 1, __ATOMIC_RELEASE);
        lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
        lapic_write(LAPIC_REG_LVT_TIMER,
                    LVT_TIMER_ONESHOT | LAPIC_TIMER_VECTOR);
        lapic_write(LAPIC_REG_TIMER_ICR, (uint32_t)ticks);
        return 0;
    }
}

/* Exported vtable for timer HAL selection */
timer_driver_t lapic_driver = {
    .name        = "LAPIC",
    .init        = lapic_init_wrapper,
    .get_ticks   = lapic_get_ticks,
    .sleep_ms    = lapic_sleep_ms,
    .get_freq    = lapic_get_freq,
    .read_ns     = mono_ns_coarse,
    .arm_oneshot = lapic_timer_arm_oneshot,
};

static uint64_t s_lapic_unfired_counts = 0ULL;
static uint64_t s_lapic_last_tsc = 0ULL;

static uint64_t lapic_timer_handler(struct interrupt_frame *frame)
{
    /* Preserve hardware expiration phase across delayed ISR delivery: in
     * periodic mode the counter already reloaded at expiration, so any
     * progress below ICR belongs to the new period. */
    if (!__atomic_load_n(&s_oneshot_armed, __ATOMIC_ACQUIRE)) {
        uint32_t isr_icr = lapic_read(LAPIC_REG_TIMER_ICR);
        uint32_t isr_ccr = lapic_read(LAPIC_REG_TIMER_CCR);
        uint64_t late_counts = (isr_icr > isr_ccr) ? (uint64_t)(isr_icr - isr_ccr) : 0ULL;
        __atomic_store_n(&s_lapic_unfired_counts, late_counts, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&s_lapic_unfired_counts, 0ULL, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_lapic_last_tsc, lapic_rdtsc(), __ATOMIC_RELEASE);
    lapic_tick_count++;
    timer_tick_callback_fire();
    lapic_eoi();

    /* Advance the PMTMR 64-bit epoch before any time reader runs (no-op
     * unless PMTMR is the active monotonic source). Keeps the wrap-extend
     * fresh far faster than the 24-bit ~4.69 s wrap. */
    {
        extern void mono_clock_pmtmr_advance(void);
        extern void mono_clock_stall_check(void);
        mono_clock_pmtmr_advance();
        mono_clock_stall_check();
    }

    /* Update KUSER_SHARED_DATA time fields for user-mode readers */
    {
        extern void kusd_update_time(void);
        kusd_update_time();
    }

    /* NT timer queue scan: fire/rearm any armed timers whose due_ns
     * has been reached. Safe from ISR -- uses irqsave spinlock and
     * event_set() (documented IRQ-safe). */
    {
        extern void nt_timer_tick(void);
        nt_timer_tick();
    }

    /* Fire expired kernel_timer_t timers (tick-based, DPC-associated) BEFORE
     * the DPC drain so a fired timer's DPC drains in the same tick. */
    {
        extern uint32_t ktimer_expire_current_cpu(void);
        ktimer_expire_current_cpu();
    }

    /* Drain pending DPCs after EOI (LAPIC can accept new interrupts)
     * but before schedule (DPC work completes before thread dispatch).
     * The tick work above ran at CLOCK_LEVEL; DPCs and schedule run at
     * DISPATCH_LEVEL, so lower first. */
    {
        extern void dpc_watchdog_tick(void);
        extern uint32_t dpc_drain_current_cpu(void);
        dpc_watchdog_tick();   /* per-tick budget refill + sustained-depth check */
        if (irql_tick_lower_to_dispatch(frame->irql))
            dpc_drain_current_cpu();
    }

    /* One-shot fired: restore periodic mode IMMEDIATELY -- the periodic
     * heartbeat (scheduler, NT timers, DPC drain) must never silently
     * stop. Minimal reprogram, no logging in the ISR. The tickless-idle
     * governor will own true one-shot residency when it lands. */
    if (__atomic_exchange_n(&s_oneshot_armed, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&s_lapic_unfired_counts, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s_lapic_last_tsc, lapic_rdtsc(), __ATOMIC_RELEASE);
        /* Preserve a concurrent quiesce's mask bit: an rt_call on
         * another CPU may have masked the LVT after this interrupt was
         * accepted, and the restore must not unmask it into firmware */
        uint32_t cur = lapic_read(LAPIC_REG_LVT_TIMER);
        uint64_t icr64 = (cal_ticks_per_ms > 0 && lapic_timer_hz > 0)
                           ? (uint64_t)cal_ticks_per_ms * 1000ULL
                                 / lapic_timer_hz
                           : 10000000ULL;
        uint32_t icr = (icr64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu
                                               : (uint32_t)icr64;
        lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
        lapic_write(LAPIC_REG_LVT_TIMER,
                    LVT_TIMER_PERIODIC | LAPIC_TIMER_VECTOR
                        | (cur & LVT_MASKED));
        lapic_write(LAPIC_REG_TIMER_ICR, icr ? icr : 1);
    }

    return schedule(frame);
}

/* Quiesce/resume fixup: an armed one-shot whose deadline expired while
 * the LVT was masked never reaches the ISR auto-restore -- the heartbeat
 * would stay silently stopped after a UEFI runtime call. Conservatively
 * drop the pending one-shot and force periodic mode (the consumer
 * re-arms; losing a one-shot event beats losing the scheduler tick). */
void lapic_timer_resume_fixup(void)
{
    /* BSP-only: s_oneshot_armed is BSP heartbeat state. An AP resuming
     * from a UEFI runtime call must restore only its own saved LVT --
     * consuming the flag here would lose the BSP's pending one-shot and
     * program the AP's local timer as periodic/unmasked. */
    {
        struct per_cpu_data *me = smp_this_cpu();
        if (me && me->cpu_id != 0)
            return;
    }
    if (__atomic_exchange_n(&s_oneshot_armed, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&s_lapic_unfired_counts, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s_lapic_last_tsc, lapic_rdtsc(), __ATOMIC_RELEASE);
        uint64_t icr64 = (cal_ticks_per_ms > 0 && lapic_timer_hz > 0)
                           ? (uint64_t)cal_ticks_per_ms * 1000ULL
                                 / lapic_timer_hz
                           : 10000000ULL;
        uint32_t icr = (icr64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu
                                               : (uint32_t)icr64;
        lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
        lapic_write(LAPIC_REG_LVT_TIMER,
                    LVT_TIMER_PERIODIC | LAPIC_TIMER_VECTOR);
        lapic_write(LAPIC_REG_TIMER_ICR, icr ? icr : 1);
    }
}

void lapic_timer_init(uint32_t hz)
{
    uint32_t icr;

    if (!lapic_base)
        return;

    lapic_timer_hz = hz;

    /* Calculate ICR from calibrated frequency, or use xv6 fallback.
     * 64-bit math: ticks/ms * 1000 wraps u32 above ~4.29 GHz rates. */
    if (cal_ticks_per_ms > 0) {
        uint64_t icr64 = (uint64_t)cal_ticks_per_ms * 1000ULL / hz;
        icr = (icr64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)icr64;
        if (icr == 0)
            icr = 1;
    } else {
        /* xv6 hardcoded: ICR=10000000 with div=1 works on QEMU + most HW */
        icr = 10000000;
    }

    /* Register handler on dedicated LAPIC timer vector */
    idt_register_handler(LAPIC_TIMER_VECTOR, lapic_timer_handler);

    /* ---- Drain stale ISR bits ----
     * During early boot, hardware interrupts may fire before handlers are
     * registered (between IOAPIC route setup and sti).  If an interrupt
     * completes without proper EOI, its ISR bit stays set and blocks ALL
     * interrupts in the same priority class (same 16-vector group).
     *
     * The LAPIC timer fires on LAPIC_TIMER_VECTOR (priority class 2 = vec
     * 32-47).  A stuck ISR bit anywhere in 32-47 (e.g., mouse vec 44)
     * prevents the engine from delivering our timer interrupt.
     *
     * Fix: send multiple EOIs to drain any stale ISR bits before starting
     * the timer.  lapic_eoi() clears the highest-priority ISR bit each
     * time; 16 iterations clears the entire 32-47 class. */
    {
        uint32_t drain;
        uint32_t isr_before = lapic_read(0x110);  /* ISR bits 32-63 */
        for (drain = 0; drain < 16; drain++)
            lapic_eoi();
        if (isr_before) {
            klog(LOG_WARN, "lapic",
                 "Drained stale ISR bits: 0x%x (cleared %u EOIs)",
                 (uint64_t)isr_before, (uint64_t)drain);
        }
    }

    /* Configure LAPIC timer: divide by 1, periodic mode, dedicated vector */
    __atomic_store_n(&s_lapic_unfired_counts, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_lapic_last_tsc, lapic_rdtsc(), __ATOMIC_RELEASE);
    __atomic_store_n(&s_oneshot_armed, 0, __ATOMIC_RELEASE);
    lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
    lapic_write(LAPIC_REG_LVT_TIMER, LVT_TIMER_PERIODIC | LAPIC_TIMER_VECTOR);
    lapic_write(LAPIC_REG_TIMER_ICR, icr);

    klog(LOG_INFO, "lapic",
         "LAPIC timer: periodic, vec=%u, ICR=%u, div=1 (%s, %u Hz target)",
         (uint64_t)LAPIC_TIMER_VECTOR, (uint64_t)icr,
         cal_ticks_per_ms > 0 ? "calibrated" : "fallback",
         (uint64_t)hz);
}

/* Overflow-safe freestanding TSC delta -> ns conversion using bounded 64-bit
 * arithmetic (avoids __uint128_t division / __udivti3 in -nostdlib builds). */
static uint64_t lapic_tsc_delta_to_ns(uint64_t delta, uint64_t freq_hz)
{
    uint64_t sec, rem;

    if (freq_hz == 0ULL || delta == 0ULL)
        return 0ULL;
    sec = delta / freq_hz;
    rem = delta % freq_hz;
    while (rem > (~0ULL / 1000000000ULL) && freq_hz > 1ULL) {
        rem >>= 1;
        freq_hz >>= 1;
    }
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq_hz;
}

/* Reconcile elapsed time at heartbeat reprogramming.
 * Preferred (when tsc_elapsed_ns > 0, derived from invariant/calibrated TSC
 * anchored at the last tick/rebase):
 *   - irr_any != 0: one pending interrupt will charge 1 old period when it
 *     runs; include any carried_unfired_counts from a shortened one-shot and
 *     bank excess ((carried_ns + tsc_elapsed_ns) - old_period_ns) directly so
 *     multi-period SMIs, consecutive rebases, and post-reload progress are
 *     preserved without CCR ambiguity or double-counting.
 *   - irr_any == 0: convert tsc_elapsed_ns into elapsed_counts for the
 *     unfired-deadline one-shot accumulator.
 * Fallback (no calibrated TSC, tsc_elapsed_ns == 0):
 *   - Use ordered ccr1 -> irr1 -> ccr2 -> ICR=0 -> irr2 snapshot. */
static void lapic_reconcile_elapsed(uint32_t old_hz, uint32_t old_icr,
                                    uint32_t ccr1, int irr1,
                                    uint32_t ccr2, int irr2, int was_oneshot,
                                    uint64_t carried_unfired_counts,
                                    uint64_t tsc_elapsed_ns, uint32_t ticks_per_ms,
                                    uint64_t *out_extra_ticks,
                                    uint64_t *out_bank_ns,
                                    uint64_t *out_unfired_counts)
{
    uint64_t extra_ticks = 0ULL;
    uint64_t bank_ns = 0ULL;
    uint64_t unfired_counts = 0ULL;
    int irr_any = (irr1 || irr2) ? 1 : 0;

    if (tsc_elapsed_ns > 0ULL) {
        if (irr_any) {
            uint64_t old_period_ns = (old_hz > 0u) ? (1000000000ULL / (uint64_t)old_hz) : 0ULL;
            uint64_t carried_ns = (ticks_per_ms > 0u)
                ? ((carried_unfired_counts * 1000000ULL) / (uint64_t)ticks_per_ms)
                : 0ULL;
            uint64_t total_ns = carried_ns + tsc_elapsed_ns;
            extra_ticks = 1ULL;
            if (total_ns > old_period_ns)
                bank_ns = total_ns - old_period_ns;
        } else if (ticks_per_ms > 0u) {
            uint64_t inc_counts = (tsc_elapsed_ns * (uint64_t)ticks_per_ms) / 1000000ULL;
            unfired_counts = carried_unfired_counts + inc_counts;
        } else {
            unfired_counts = carried_unfired_counts;
        }
    } else if (irr1) {
        extra_ticks = 1ULL;
        if (!was_oneshot && old_icr > ccr2 && ticks_per_ms > 0u)
            bank_ns = ((uint64_t)(old_icr - ccr2) * 1000000ULL) / (uint64_t)ticks_per_ms;
    } else if (irr2) {
        extra_ticks = 1ULL;
        if (!was_oneshot && ccr2 > ccr1 && old_icr > ccr2 && ticks_per_ms > 0u)
            bank_ns = ((uint64_t)(old_icr - ccr2) * 1000000ULL) / (uint64_t)ticks_per_ms;
    } else {
        uint64_t ccr_progress = (old_icr > ccr2) ? (uint64_t)(old_icr - ccr2) : 0ULL;
        /* In periodic mode without a pending IRR, old_icr - ccr2 is ALREADY
         * the complete elapsed count since the hardware reload (including any
         * delayed-ISR latency); only shortened one-shots carry prior counts. */
        unfired_counts = was_oneshot ? (carried_unfired_counts + ccr_progress) : ccr_progress;
    }

    *out_extra_ticks = extra_ticks;
    *out_bank_ns = bank_ns;
    *out_unfired_counts = unfired_counts;
}

#ifdef KERNEL_TESTS
void lapic_test_reconcile_elapsed(uint32_t old_hz, uint32_t old_icr,
                                  uint32_t ccr1, int irr1,
                                  uint32_t ccr2, int irr2, int was_oneshot,
                                  uint64_t carried_unfired_counts,
                                  uint64_t tsc_elapsed_ns, uint32_t ticks_per_ms,
                                  uint64_t *out_extra_ticks,
                                  uint64_t *out_bank_ns,
                                  uint64_t *out_unfired_counts)
{
    lapic_reconcile_elapsed(old_hz, old_icr, ccr1, irr1, ccr2, irr2, was_oneshot,
                            carried_unfired_counts, tsc_elapsed_ns, ticks_per_ms,
                            out_extra_ticks, out_bank_ns, out_unfired_counts);
}
#endif

int lapic_timer_set_hz(uint32_t new_hz)
{
    uint32_t icr;

    if (!lapic_base || cal_ticks_per_ms == 0 || new_hz == 0)
        return -1;

    /* BSP-only: the heartbeat is the BSP's LAPIC timer (AP LVTs are
     * masked); reprogramming an AP's local timer would publish a new
     * global rate without changing the actual tick source. AP-side
     * routing arrives with the per-CPU timer bring-up. */
    {
        struct per_cpu_data *me = smp_this_cpu();
        if (me && me->cpu_id != 0)
            return -1;   /* caller logs after releasing its locks */
    }

    {
        uint64_t icr64 = (uint64_t)cal_ticks_per_ms * 1000ULL / new_hz;
        icr = (icr64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)icr64;
        if (icr == 0u)
            icr = 1u;
    }

    /* Quiesce the outgoing countdown (Intel SDM Vol 3A 10.5.4: writing ICR=0
     * stops the LAPIC timer immediately) BEFORE sampling post-quiesce IRR and
     * publishing the new epoch. Reconcile elapsed time from the calibrated TSC
     * anchor (s_lapic_last_tsc) when available so multi-period SMIs and
     * post-reload progress are accounted exactly without CCR ambiguity. */
    {
        uint32_t irr_reg = 0x200u + (((uint32_t)LAPIC_TIMER_VECTOR >> 5) * 0x10u);
        uint32_t irr_bit = 1u << ((uint32_t)LAPIC_TIMER_VECTOR & 31u);
        uint32_t cur_lvt = lapic_read(LAPIC_REG_LVT_TIMER);
        uint32_t mask_bit = cur_lvt & LVT_MASKED;
        int was_oneshot = __atomic_load_n(&s_oneshot_armed, __ATOMIC_ACQUIRE);
        uint64_t carried = __atomic_load_n(&s_lapic_unfired_counts, __ATOMIC_ACQUIRE);
        uint32_t old_icr = lapic_read(LAPIC_REG_TIMER_ICR);
        uint32_t ccr1 = lapic_read(LAPIC_REG_TIMER_CCR);
        int irr1 = (lapic_read(irr_reg) & irr_bit) ? 1 : 0;
        uint32_t ccr2 = lapic_read(LAPIC_REG_TIMER_CCR);
        uint64_t tsc_prev = __atomic_load_n(&s_lapic_last_tsc, __ATOMIC_ACQUIRE);
        /* Use mono_tsc_hz() (returns 0 if TSC lacks CPU_FEATURE_TSC_INV,
         * failed qualification, or was demoted by the drift watchdog). */
        uint64_t tsc_freq = mono_tsc_hz();
        uint64_t tsc_now;
        uint64_t tsc_elapsed_ns = 0ULL;
        int irr2;
        uint64_t unfired = 0ULL;
        uint64_t extra_ticks = 0ULL;
        uint64_t partial_ns = 0ULL;

        lapic_write(LAPIC_REG_TIMER_ICR, 0u);
        tsc_now = lapic_rdtsc();
        irr2 = (lapic_read(irr_reg) & irr_bit) ? 1 : 0;
        __atomic_store_n(&s_lapic_last_tsc, tsc_now, __ATOMIC_RELEASE);

        if (tsc_freq > 0ULL && tsc_prev > 0ULL && tsc_now > tsc_prev) {
            tsc_elapsed_ns = lapic_tsc_delta_to_ns(tsc_now - tsc_prev, tsc_freq);
        }

        lapic_reconcile_elapsed(lapic_timer_hz, old_icr, ccr1, irr1, ccr2, irr2,
                                was_oneshot, carried, tsc_elapsed_ns,
                                cal_ticks_per_ms,
                                &extra_ticks, &partial_ns, &unfired);

        if (extra_ticks != 0ULL) {
            mono_clock_tick_rebase_partial(new_hz, partial_ns, extra_ticks);
            __atomic_store_n(&s_lapic_unfired_counts, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&s_oneshot_armed, 0, __ATOMIC_RELEASE);
            lapic_timer_hz = new_hz;
            lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
            lapic_write(LAPIC_REG_LVT_TIMER,
                        LVT_TIMER_PERIODIC | LAPIC_TIMER_VECTOR | mask_bit);
            lapic_write(LAPIC_REG_TIMER_ICR, icr);
        } else {
            if (unfired == 0ULL) {
                mono_clock_tick_rebase_partial(new_hz, 0ULL, 0ULL);
                __atomic_store_n(&s_oneshot_armed, 0, __ATOMIC_RELEASE);
                lapic_timer_hz = new_hz;
                lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
                lapic_write(LAPIC_REG_LVT_TIMER,
                            LVT_TIMER_PERIODIC | LAPIC_TIMER_VECTOR | mask_bit);
                lapic_write(LAPIC_REG_TIMER_ICR, icr);
            } else if (unfired < (uint64_t)icr) {
                uint32_t first_icr = (uint32_t)((uint64_t)icr - unfired);
                if (first_icr == 0u)
                    first_icr = 1u;
                __atomic_store_n(&s_lapic_unfired_counts, unfired, __ATOMIC_RELEASE);
                mono_clock_tick_rebase_partial(new_hz, 0ULL, 0ULL);
                lapic_timer_hz = new_hz;
                __atomic_store_n(&s_oneshot_armed, 1, __ATOMIC_RELEASE);
                lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
                lapic_write(LAPIC_REG_LVT_TIMER,
                            LVT_TIMER_ONESHOT | LAPIC_TIMER_VECTOR | mask_bit);
                lapic_write(LAPIC_REG_TIMER_ICR, first_icr);
            } else {
                uint64_t bank_counts = unfired - (uint64_t)icr;
                if (bank_counts > 0ULL) {
                    partial_ns = (bank_counts * 1000000ULL) / (uint64_t)cal_ticks_per_ms;
                }
                __atomic_store_n(&s_lapic_unfired_counts, (uint64_t)icr, __ATOMIC_RELEASE);
                mono_clock_tick_rebase_partial(new_hz, partial_ns, 0ULL);
                lapic_timer_hz = new_hz;
                __atomic_store_n(&s_oneshot_armed, 1, __ATOMIC_RELEASE);
                lapic_write(LAPIC_REG_TIMER_DCR, TIMER_DIV_1);
                lapic_write(LAPIC_REG_LVT_TIMER,
                            LVT_TIMER_ONESHOT | LAPIC_TIMER_VECTOR | mask_bit);
                lapic_write(LAPIC_REG_TIMER_ICR, 1u);
            }
        }
    }

    /* No logging here: timer_set_tick_hz holds the mode lock across this
     * call and klog can flush to disk -- the syscall layer logs after
     * releasing every lock */
    return 0;
}
