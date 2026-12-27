/* ============================================================================
 * hpet.c -- HPET main counter driver
 *
 * Maps the HPET MMIO registers as UC, reads capabilities, enables the
 * free-running main counter, and carries a 32-bit one on to 64 bits. Does NOT use timer comparators.
 * ============================================================================ */

#include "kernel/drivers/hpet.h"
#include "kernel/acpi.h"
#include "kernel/mm/vmm.h"
#include "kernel/klog.h"
#include "kernel/timer.h"

/* HPET register offsets */
#define HPET_CAP_REG    0x000   /* General Capabilities (64-bit) */
#define HPET_CFG_REG    0x010   /* General Configuration (32-bit) */
#define HPET_COUNTER    0x0F0   /* Main Counter Value (64-bit) */

/* Capability bits */
#define HPET_CAP_64BIT  (1ULL << 13)    /* the main counter is 64 bits wide */

/* Configuration bits */
#define HPET_ENABLE_CNF 0x01    /* Enable main counter */
#define HPET_LEG_RT_CNF 0x02    /* timers 0 and 1 take over IRQ 0 and 8 */
#define HPET_CFG_RESERVED 0xFFFF00FCu   /* bits 8 to 15 are firmware's */
#define HPET_PERIOD_MIN_FS 100000u      /* 10 GHz, faster than any HPET */
#define HPET_PERIOD_MAX_FS 100000000u   /* 10 MHz, the slowest allowed */
#define HPET_TIMER_CFG(n)  (0x100u + 0x20u * (n))
#define HPET_TN_INT_ENB 0x04    /* the comparator raises its interrupt */

#define HPET_BACK_MOST   (1u << 29)      /* counts: 1/8 of a 32-bit wrap, 5.4 s at 100 MHz */
#define HPET_EPOCH_STALE (1ull << 24)    /* counts: 1/256 of a 32-bit wrap, 0.17 s at 100 MHz */

/* State */
static volatile uint8_t *s_base;     /* UC-mapped MMIO base */
static uint64_t s_freq_hz;           /* counter frequency in Hz */
static uint64_t s_period_fs;         /* femtoseconds per tick */
static int      s_available;
static int      s_wide;              /* the counter is 64 bits wide */
static uint64_t s_extended;          /* a 32-bit counter's count, wraps included */

/* MMIO accessors */
static inline uint32_t hpet_rd32(uint32_t offset)
{
    return *(volatile uint32_t *)(s_base + offset);
}

static inline uint64_t hpet_rd64(uint32_t offset)
{
    return *(volatile uint64_t *)(s_base + offset);
}

static inline void hpet_wr32(uint32_t offset, uint32_t val)
{
    *(volatile uint32_t *)(s_base + offset) = val;
}

static uint32_t hpet_raw32(void)
{
    return hpet_rd32(HPET_COUNTER);
}

void hpet_counter_only(volatile uint8_t *regs)
{
    volatile uint32_t *cfg = (volatile uint32_t *)(regs + HPET_CFG_REG);
    uint32_t timers = ((*(volatile uint32_t *)(regs + HPET_CAP_REG) >> 8) & 0x1Fu) + 1u, i;

    *cfg &= ~(uint32_t)(HPET_ENABLE_CNF | HPET_LEG_RT_CNF);
    for (i = 0; i < timers; i++)
        *(volatile uint32_t *)(regs + HPET_TIMER_CFG(i)) &= ~(uint32_t)HPET_TN_INT_ENB;
}

/* The address may be wrong, so nothing is written before the page has said that
 * it is an HPET: the loader's page tables are reserved memory as well. The upper
 * half of an entry is its frame's address in units of 4 GiB, which is under the
 * shortest period for all memory below 400 TiB. A device whose period is out of range may
 * hold IRQ 0 all the same: it gives that up when its configuration register has
 * no bit set that the specification reserves, which an entry of a table has. */
uint32_t hpet_take(volatile uint8_t *regs)
{
    volatile uint32_t *cfg = (volatile uint32_t *)(regs + HPET_CFG_REG);
    uint32_t period = *(volatile uint32_t *)(regs + HPET_CAP_REG + 4u);

    if (period >= HPET_PERIOD_MIN_FS && period <= HPET_PERIOD_MAX_FS) {
        hpet_counter_only(regs);
        return period;
    }
    if ((*cfg & HPET_CFG_RESERVED) == 0)
        *cfg &= ~(uint32_t)(HPET_ENABLE_CNF | HPET_LEG_RT_CNF);
    return 0;
}

/* The table's address is firmware's word, and the setup writes there. */
int hpet_addr_in_ram(uint64_t phys, const struct boot_mmap_entry *map, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        uint32_t type = map[i].uefi_memory_type;

        if (type == UEFI_MMAP_RESERVED || type == UEFI_MMAP_MMIO || type == UEFI_MMAP_MMIO_PORT)
            continue;
        if (map[i].base_addr >= phys ? map[i].base_addr - phys < 4096u && map[i].length != 0
                                     : phys - map[i].base_addr < map[i].length)
            return 1;
    }
    return 0;
}

/* The specification never gives revision 0; an absent device reads all ones. */
int hpet_id_valid(uint32_t id)
{
    return id != 0xFFFFFFFFu && (id & 0xFFu) != 0;
}

/* ---- Init ---------------------------------------------------------------- */

int hpet_init(void)
{
    uint64_t hpet_phys;
    uint64_t cap;
    uint32_t period;

    s_available = 0;

    hpet_phys = acpi_get_hpet_base();
    if (hpet_phys == 0) {
        klog(LOG_DEBUG, "hpet", "HPET: not present (no ACPI table)");
        return -1;
    }

    /* Reject bogus addresses */
    if (hpet_phys < 0x100000 || (hpet_phys & 0xFFF) != 0) {
        klog(LOG_WARN, "hpet", "HPET: invalid MMIO address 0x%p",
             hpet_phys);
        return -1;
    }

    if (hpet_addr_in_ram(hpet_phys, g_boot_info.mmap, g_boot_info.mmap_count)) {
        klog(LOG_WARN, "hpet", "HPET: address 0x%p is memory, not a device", hpet_phys);
        return -1;
    }

    /* Map 4 KiB as UC -- HPET MMIO through WB pages causes MCE */
    s_base = (volatile uint8_t *)vmm_map_mmio_uc(hpet_phys, 4096);
    if (!s_base) {
        klog(LOG_WARN, "hpet", "HPET: UC mapping failed");
        return -1;
    }

    /* Probe: reject non-functional hardware */
    {
        uint32_t probe = hpet_rd32(HPET_CAP_REG);
        if (!hpet_id_valid(probe)) {
            klog(LOG_WARN, "hpet", "HPET: non-functional (probe=0x%x)",
                 (uint64_t)probe);
            vmm_unmap_mmio((void *)s_base, 4096);
            s_base = (volatile uint8_t *)0;
            return -1;
        }
    }

    cap = hpet_rd64(HPET_CAP_REG);
    period = hpet_take(s_base);
    if (period == 0) {
        klog(LOG_WARN, "hpet", "HPET: invalid period %u fs", cap >> 32);
        vmm_unmap_mmio((void *)s_base, 4096);
        s_base = (volatile uint8_t *)0;
        return -1;
    }

    s_period_fs = (uint64_t)period;
    s_freq_hz = 1000000000000000ULL / s_period_fs;

    /* Enable the main counter */
    hpet_wr32(HPET_CFG_REG, hpet_rd32(HPET_CFG_REG) | HPET_ENABLE_CNF);

    if (!counter_advances(hpet_raw32)) {
        klog(LOG_WARN, "hpet", "HPET: the counter stands still, not used");
        hpet_counter_only(s_base);
        vmm_unmap_mmio((void *)s_base, 4096);
        s_base = (volatile uint8_t *)0;
        return -1;
    }

    s_wide = (cap & HPET_CAP_64BIT) != 0;
    s_extended = hpet_rd32(HPET_COUNTER);
    s_available = 1;

    klog(LOG_INFO, "hpet", "HPET: %u MHz (%u fs/tick), %u-bit counter enabled",
         (uint64_t)(s_freq_hz / 1000000), (uint64_t)s_period_fs, (uint64_t)(s_wide ? 64u : 32u));

    return 0;
}

/* ---- API ----------------------------------------------------------------- */

int hpet_available(void)
{  /* INTENTIONAL-STUB: the accessor of the flag that hpet_init() sets once the
    * counter works, not a placeholder return */
    return s_available;
}

uint64_t hpet_frequency_hz(void)
{
    return s_available ? s_freq_hz : 0;
}

uint64_t hpet_counter_mask(void)
{
    return s_wide ? ~0ull : 0xFFFFFFFFull;
}

uint64_t hpet_extend(uint64_t last, uint32_t raw)
{
    uint32_t on = raw - (uint32_t)last;

    /* The last bit of a wrap is a counter that went back: taken for a wrap, one count back
     * would be 43 s that passed. */
    return on >= 0u - HPET_BACK_MOST ? last : last + on;
}

uint64_t hpet_count_from(uint64_t *epoch, uint32_t (*raw)(void), int publish)
{
    for (;;) {
        uint64_t last = __atomic_load_n(epoch, __ATOMIC_ACQUIRE);
        uint64_t now = hpet_extend(last, raw());

        /* The count goes on from the epoch whoever wrote it, so a reader leaves a fresh one
         * alone: writing it each time has every CPU contend for its line. */
        if (now != last && (publish || now - last >= HPET_EPOCH_STALE)) {
            if (__atomic_compare_exchange_n(epoch, &last, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return now;
        } else if (__atomic_load_n(epoch, __ATOMIC_ACQUIRE) == last) {
            return now;
        }
        /* The epoch moved while the counter was read. A reader held up there for a whole wrap
         * has a count that is one short, so it reads again. */
    }
}

uint64_t hpet_device_count(void *regs)
{
    volatile uint8_t *count = (regs ? (volatile uint8_t *)regs : s_base) + HPET_COUNTER;

    return s_wide ? *(volatile uint64_t *)count : *(volatile uint32_t *)count;
}

uint64_t hpet_read_counter(void)
{
    if (!s_available) return 0;
    return s_wide ? hpet_rd64(HPET_COUNTER) : hpet_count_from(&s_extended, hpet_raw32, 0);
}

void hpet_sync(void)
{
    if (s_available && !s_wide)
        (void)hpet_count_from(&s_extended, hpet_raw32, 1);
}

uint64_t hpet_ns(void)
{
    uint64_t ticks;
    if (!s_available) return 0;

    ticks = hpet_read_counter();
    /* ns = ticks * period_fs / 1000000 (fs -> ns). The naive product
     * ticks * period_fs overflows u64 after ~5 h of uptime (period_fs is up
     * to 1e8) even though the ns result stays in range for centuries. Split
     * the division like mono_clock's tick scaling: the quotient term carries
     * the bulk, the remainder term ( < 1e6 * period_fs ) cannot overflow. */
    return (ticks / 1000000ULL) * s_period_fs
         + ((ticks % 1000000ULL) * s_period_fs) / 1000000ULL;
}
