/* blk_core.c -- Driver globals, TSC, IRQ handlers, config change, feature helpers */

#define BLK_DEFINE_GLOBALS
#include "kernel/drivers/virtio/blk_internal.h"

void calibrate_tsc(void)
{
    uint64_t start, end;
    uint32_t i;
    start = rdtsc_read();
    for (i = 0; i < 1000; i++)
        __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
    end = rdtsc_read();
    /* 1000 port reads ≈ 1000 µs ≈ 1 ms */
    tsc_per_us = (end - start) / 1000;
    if (tsc_per_us == 0)
        tsc_per_us = 2000;  /* Fallback */
}

/* ---- MSI-X IRQ handlers ---- */

/* Queue completion interrupt -- device placed buffers in the used ring.
 * The ctx pointer carries the queue index. */
void virtio_blk_queue_irq(uint8_t vector, void *ctx)
{
    int qi = (int)(uintptr_t)ctx;
    (void)vector;

    /* No ring is read here: shutdown may be freeing it on another CPU. The
     * high-priority queue has a vector of its own. */
    if (qi >= 0 && qi < (int)num_queues) {
        virtio_irq_flags[qi] = 1;
        if (blk_use_events)
            event_set(&io_completions[qi]);
    }
}

/* Config change interrupt -- device resized, topology changed, etc.
 * VirtIO 1.2 §4.1.4.5: ISR bit 1 indicates device config has changed. */
void virtio_blk_config_irq(uint8_t vector, void *ctx)
{
    (void)vector;
    (void)ctx;

    /* Read ISR to acknowledge interrupt (read clears pending bits) */
    uint8_t isr = 0;
    if (blk_dev.isr_cfg) {
        isr = virtio_read_isr(&blk_dev);
    }

    /* Check DEVICE_NEEDS_RESET (status bit 6) -- fatal condition */
    uint8_t st = virtio_get_status(&blk_dev);
    if (st & VIRTIO_STATUS_DEVICE_NEEDS_RESET) {
        klog(LOG_DEBUG, "virtio", "Config ISR: DEVICE_NEEDS_RESET -- reset required");
        return;
    }

    /* Bit 1 = configuration change (capacity, topology, writeback) */
    if (isr & VIRTIO_PCI_ISR_CONFIG) {
        virtio_blk_handle_config_change();
    }
}

/* ---- Live config change handling ---- */

/* The disk's size in sectors, both halves from one generation of the device's
 * configuration. Returns 0, or -1 when it never holds still for that. */
int virtio_blk_read_capacity(uint64_t *capacity)
{
    volatile uint32_t *cap = (volatile uint32_t *)(blk_dev.device_cfg + VIRTIO_BLK_CFG_CAPACITY);
    uint32_t tries;

    for (tries = 0; tries < 100u; tries++) {
        uint8_t gen = virtio_read_config_generation(&blk_dev);
        uint64_t sectors = ((uint64_t)mmio_read32(cap + 1) << 32) | (uint64_t)mmio_read32(cap);

        if (virtio_read_config_generation(&blk_dev) == gen) {
            *capacity = sectors;
            return 0;
        }
    }
    return -1;
}

/* Atomically re-read device configuration using config_generation loop.
 * Detects changes to capacity, topology, and writeback mode.
 * Called from config change ISR -- keep fast and non-blocking. */
void virtio_blk_handle_config_change(void)
{
    if (!blk_initialized || !blk_dev.device_cfg)
        return;

    uint64_t new_capacity;

    if (virtio_blk_read_capacity(&new_capacity) != 0)
        return;

    /* ---- Detect capacity change (hot-resize) ---- */
    if (new_capacity != disk_capacity) {
        uint64_t old_capacity = disk_capacity;
        disk_capacity = new_capacity;

        if (new_capacity > old_capacity) {
            /* Disk grew -- safe, notify block device layer */
            klog(LOG_DEBUG, "virtio",
                   "Config change: capacity increased %u -> %u sectors (hot-resize)",
                   old_capacity, new_capacity);
            blkdev_update_capacity("virtio0", virtio_blk_block_count());  /* logical blocks */
        } else {
            /* Disk shrunk -- dangerous! Data beyond new boundary is lost.
             * Log critical warning but still update to prevent OOB I/O. */
            klog(LOG_DEBUG, "virtio",
                   "Config change: WARNING capacity decreased %u -> %u sectors",
                   old_capacity, new_capacity);
            blkdev_update_capacity("virtio0", virtio_blk_block_count());  /* logical blocks */
        }

        error_stats.config_changes++;
    }

    /* ---- Detect topology change ---- */
    if (has_topology && blk_dev.device_cfg) {
        uint8_t new_phys_exp = mmio_read8(
            (volatile uint8_t *)(blk_dev.device_cfg + VIRTIO_BLK_CFG_PHYS_BLK_EXP));
        uint32_t new_opt_io = mmio_read32(
            (volatile uint32_t *)(blk_dev.device_cfg + VIRTIO_BLK_CFG_OPT_IO_SIZE));

        if (new_phys_exp != topo.physical_block_exp ||
            new_opt_io != topo.opt_io_size) {
            klog(LOG_DEBUG, "virtio",
                   "Config change: topology phys_exp %u->%u opt_io %u->%u",
                   (uint64_t)topo.physical_block_exp, (uint64_t)new_phys_exp,
                   (uint64_t)topo.opt_io_size, (uint64_t)new_opt_io);
            topo.physical_block_exp = new_phys_exp;
            topo.alignment_offset = mmio_read8(
                (volatile uint8_t *)(blk_dev.device_cfg + VIRTIO_BLK_CFG_ALIGN_OFFSET));
            topo.min_io_size = mmio_read16(
                (volatile uint16_t *)(blk_dev.device_cfg + VIRTIO_BLK_CFG_MIN_IO_SIZE));
            topo.opt_io_size = new_opt_io;
            error_stats.config_changes++;
        }
    }

    /* ---- Detect writeback mode change ---- */
    if (has_config_wce && blk_dev.device_cfg) {
        volatile uint8_t *wb = (volatile uint8_t *)
            (blk_dev.device_cfg + VIRTIO_BLK_CFG_WRITEBACK);
        uint8_t new_wb = mmio_read8(wb);
        /* We don't cache writeback state currently -- just log the change */
        klog(LOG_DEBUG, "virtio", "Config change: writeback=%u", (uint64_t)new_wb);
    }
}

/* ---- Feature negotiation ---- */
uint32_t read_device_features(uint32_t page)
{
    volatile uint8_t *cfg = blk_dev.common_cfg;
    mmio_write32((volatile uint32_t *)(cfg + VIRTIO_COMMON_DFSELECT), page);
    return mmio_read32((volatile uint32_t *)(cfg + VIRTIO_COMMON_DF));
}

void write_driver_features(uint32_t page, uint32_t features)
{
    volatile uint8_t *cfg = blk_dev.common_cfg;
    mmio_write32((volatile uint32_t *)(cfg + VIRTIO_COMMON_GFSELECT), page);
    mmio_write32((volatile uint32_t *)(cfg + VIRTIO_COMMON_GF), features);
}


