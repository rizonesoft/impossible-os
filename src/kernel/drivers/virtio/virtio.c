/* ============================================================================
 * virtio.c -- VirtIO PCI modern transport
 *
 * Split virtqueue management for VirtIO modern PCI devices.
 * Discovers config regions via PCI capabilities and uses MMIO access.
 *
 * The modern PCI transport uses vendor-specific PCI capabilities (ID 0x09)
 * to point to MMIO regions in BARs for:
 *   - Common configuration (type 1)
 *   - Notifications (type 2)
 *   - ISR status (type 3)
 *   - Device-specific config (type 4)
 * ============================================================================ */

#include "kernel/drivers/virtio/virtio.h"
#include "kernel/drivers/pci.h"
#include "kernel/drivers/pci_pm.h"
#include "kernel/mm/pmm.h"
#include "kernel/irq.h"
#include "kernel/klog.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/kimage.h"   /* mm_virt_to_dma */

/* MMIO helpers are now in virtio.h as static inline */

/* ---- Memory helpers ---- */
static void vio_memset(void *dst, uint8_t val, uint64_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--)
        *d++ = val;
}

/* ---- PCI capability list ---- */

/* A function's first 256 bytes of configuration space, read once: a walk then
 * sees one consistent list. */
#define PCI_CFG_BYTES 256u

/* Every capability takes at least a dword of 0x40..0xFF, so a longer list is
 * a cycle. */
#define PCI_CAP_LIST_MAX 48u

static void pci_cfg_snapshot(uint8_t bus, uint8_t dev, uint8_t func, uint8_t cfg[PCI_CFG_BYTES])
{
    for (uint32_t off = 0; off < PCI_CFG_BYTES; off += 4) {
        uint32_t v = pci_read32(bus, dev, func, (uint8_t)off);

        for (uint32_t b = 0; b < 4; b++)
            cfg[off + b] = (uint8_t)(v >> (8u * b));
    }
}

/* The capability after `at` (0 = the first one), or 0 at the end of the list.
 * *steps counts the walk, so a list that loops ends too. */
static uint8_t pci_cap_next(const uint8_t *cfg, uint8_t at, uint32_t *steps)
{
    uint8_t next;

    if ((*steps)++ >= PCI_CAP_LIST_MAX)
        return 0;
    if (at == 0 && !(cfg[PCI_STATUS] & PCI_STATUS_CAP_LIST))
        return 0;
    next = cfg[at == 0 ? PCI_CAP_PTR_TYPE01 : (uint8_t)(at + 1u)] & 0xFCu;
    return next >= 0x40u ? next : 0;
}

static uint32_t cfg_le32(const uint8_t *cfg, uint32_t off)
{
    return (uint32_t)cfg[off] | (uint32_t)cfg[off + 1] << 8 |
           (uint32_t)cfg[off + 2] << 16 | (uint32_t)cfg[off + 3] << 24;
}

/* ---- MMIO BAR mapping ---- */

/* The most of one register block that is mapped: what the driver uses of any of
 * them lies far below it. The notify block is mapped a page at a time. */
#define VIRTIO_REGION_MAX 0x100000u

/* A memory BAR's size from what it reads after all ones were written: the
 * writable bits. 0 = not implemented. */
static uint64_t bar_size_of(uint32_t lo, uint32_t hi, int is64)
{
    uint64_t mask = lo & 0xFFFFFFF0u;

    if (is64)
        mask |= (uint64_t)hi << 32;
    else if (mask != 0)
        mask |= 0xFFFFFFFF00000000ULL;
    return mask ? ~mask + 1u : 0;
}

/* Register `bar` is the upper half of a 64-bit BAR, not one of its own.
 * `lo` is the six BAR registers. */
static int bar_is_upper(const uint32_t *lo, uint8_t bar)
{
    uint8_t i = 0;

    while (i < bar)
        i = (uint8_t)(i + ((lo[i] & 7u) == 4u ? 2 : 1));
    return i != bar;
}

/* The device's BAR `bar`, sized once. Memory decoding is off while the BAR
 * holds the probe value, so the device never answers at a wrong address. */
static const struct virtio_bar *bar_probe(struct virtio_pci_dev *dev, uint8_t bus,
                                          uint8_t pci_dev, uint8_t func, uint8_t bar)
{
    struct virtio_bar *b;
    uint32_t regs[VIRTIO_PCI_BARS], lo, hi = 0, lo_mask, hi_mask = 0;
    uint8_t reg = (uint8_t)(PCI_BAR0 + bar * 4);
    uint16_t cmd;
    int is64;

    if (bar >= VIRTIO_PCI_BARS)
        return (const struct virtio_bar *)0;
    b = &dev->bars[bar];
    if (b->size)
        return b;
    for (uint8_t i = 0; i < VIRTIO_PCI_BARS; i++)
        regs[i] = pci_read32(bus, pci_dev, func, (uint8_t)(PCI_BAR0 + i * 4));
    lo = regs[bar];
    is64 = ((lo >> 1) & 3u) == 2u;
    if (bar_is_upper(regs, bar) || (lo & 1u) || (is64 && bar + 1 >= VIRTIO_PCI_BARS)) {
        klog(LOG_WARN, "virtio", "BAR%u is not a memory BAR (0x%x)", (uint64_t)bar, (uint64_t)lo);
        return (const struct virtio_bar *)0;
    }
    cmd = pci_read16(bus, pci_dev, func, PCI_COMMAND);
    pci_write16(bus, pci_dev, func, PCI_COMMAND, (uint16_t)(cmd & ~PCI_CMD_MEM_SPACE));
    if (is64)
        hi = pci_read32(bus, pci_dev, func, (uint8_t)(reg + 4));
    pci_write32(bus, pci_dev, func, reg, 0xFFFFFFFFu);
    lo_mask = pci_read32(bus, pci_dev, func, reg);
    pci_write32(bus, pci_dev, func, reg, lo);
    if (is64) {
        pci_write32(bus, pci_dev, func, (uint8_t)(reg + 4), 0xFFFFFFFFu);
        hi_mask = pci_read32(bus, pci_dev, func, (uint8_t)(reg + 4));
        pci_write32(bus, pci_dev, func, (uint8_t)(reg + 4), hi);
    }
    pci_write16(bus, pci_dev, func, PCI_COMMAND, cmd);

    b->base = ((uint64_t)hi << 32) | (lo & 0xFFFFFFF0u);
    b->size = bar_size_of(lo_mask, hi_mask, is64);
    if (b->base == 0 || b->size == 0 || (b->base & (b->size - 1u)) != 0) {
        klog(LOG_WARN, "virtio", "BAR%u at 0x%lx (size 0x%lx) is not usable",
             (uint64_t)bar, b->base, b->size);
        b->size = 0;
        return (const struct virtio_bar *)0;
    }
    return b;
}

/* [offset, offset + len) lies in a BAR of `size` bytes. */
static int bar_holds(uint64_t size, uint64_t offset, uint64_t len)
{
    return len != 0 && offset < size && len <= size - offset;
}

/* Map the `len` register bytes at `offset` in BAR `bar`, uncached, in the MMIO
 * window: only the pages that hold them. NULL, saying why, when the BAR does
 * not hold them all or nothing can map them. */
static volatile uint8_t *bar_map(struct virtio_pci_dev *dev, uint8_t bus, uint8_t pci_dev,
                                 uint8_t func, uint8_t bar, uint32_t offset, uint32_t len)
{
    const struct virtio_bar *b = bar_probe(dev, bus, pci_dev, func, bar);
    uint64_t phys, page;
    volatile uint8_t *va;

    if (!b)
        return (volatile uint8_t *)0;
    if (!bar_holds(b->size, offset, len)) {
        klog(LOG_WARN, "virtio", "BAR%u (0x%lx bytes) does not hold 0x%x bytes at 0x%x",
             (uint64_t)bar, b->size, (uint64_t)len, (uint64_t)offset);
        return (volatile uint8_t *)0;
    }
    phys = b->base + offset;
    page = phys & ~0xFFFULL;
    va = (volatile uint8_t *)vmm_map_mmio_uc(page, (uint32_t)(phys - page) + len);
    if (!va) {
        klog(LOG_WARN, "virtio", "BAR%u: no room to map 0x%x bytes at 0x%lx",
             (uint64_t)bar, (uint64_t)len, phys);
        return (volatile uint8_t *)0;
    }
    return va + (phys - page);
}

/* Where in the notify block a queue's register is; 0 when it is not in it. */
static int notify_at(const struct virtio_pci_dev *dev, uint16_t notify_off, uint32_t width, uint64_t *at)
{
    *at = (uint64_t)notify_off * dev->notify_off_multiplier;
    return *at + width <= dev->notify_len;
}

volatile uint8_t *virtio_notify_reg(struct virtio_pci_dev *dev, uint16_t notify_off, uint32_t width)
{
    uint64_t at, page;
    uint32_t in_page;

    if (!notify_at(dev, notify_off, width, &at))
        return (volatile uint8_t *)0;
    page = (dev->notify_phys + at) & ~0xFFFULL;
    in_page = (uint32_t)(dev->notify_phys + at - page);
    if (!dev->notify_va || dev->notify_page != page || in_page + width > 0x1000u) {
        volatile uint8_t *va = (volatile uint8_t *)vmm_map_mmio_uc(page, in_page + width);

        if (!va)
            return (volatile uint8_t *)0;
        dev->notify_va = va;
        dev->notify_page = page;
    }
    return dev->notify_va + in_page;
}

/* With Bus Master Enable clear a function issues no memory request (PCI
 * Express Base 6.0 section 7.5.1.1.3), and the read that shows it clear comes
 * after every write the function had sent. All ones: the function is gone. */
static int dma_stopped(uint16_t cmd, uint8_t status)
{
    return cmd == 0xFFFFu || !(cmd & PCI_CMD_BUS_MASTER) || status == 0;
}

int virtio_pci_stop(struct virtio_pci_dev *dev, uint8_t bus, uint8_t pci_dev, uint8_t func)
{
    uint16_t cmd = pci_read16(bus, pci_dev, func, PCI_COMMAND);
    uint32_t wait;
    uint8_t status = 0xFF;

    if (cmd == 0xFFFFu)
        return 1;
    pci_write16(bus, pci_dev, func, PCI_COMMAND, (uint16_t)(cmd & ~PCI_CMD_BUS_MASTER));
    cmd = pci_read16(bus, pci_dev, func, PCI_COMMAND);
    if (dev->common_cfg) {
        virtio_set_status(dev, 0);
        for (wait = 100000; wait > 0; wait--) {
            status = virtio_get_status(dev);
            if (status == 0)
                break;
            __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
        }
    }
    if (status != 0)
        klog(LOG_WARN, "virtio", "Reset not acknowledged (status 0x%x)", (uint64_t)status);
    return dma_stopped(cmd, status);
}

#ifdef KERNEL_TESTS
uint8_t virtio_test_cap_next(const uint8_t *cfg, uint8_t at, uint32_t *steps)
{
    return pci_cap_next(cfg, at, steps);
}

uint64_t virtio_test_bar_size(uint32_t lo, uint32_t hi, int is64)
{
    return bar_size_of(lo, hi, is64);
}

int virtio_test_notify_at(const struct virtio_pci_dev *dev, uint16_t off, uint32_t width, uint64_t *at)
{
    return notify_at(dev, off, width, at);
}

int virtio_test_dma_stopped(uint16_t cmd, uint8_t status)
{
    return dma_stopped(cmd, status);
}

int virtio_test_bar_is_upper(const uint32_t *lo, uint8_t bar)
{
    return bar_is_upper(lo, bar);
}

int virtio_test_bar_holds(uint64_t size, uint64_t offset, uint64_t len)
{
    return bar_holds(size, offset, len);
}
#endif

/* ---- Public API ---- */

int virtio_pci_init(struct virtio_pci_dev *dev,
                    uint8_t bus, uint8_t pci_dev, uint8_t func)
{
    uint8_t  cfg[PCI_CFG_BYTES];
    uint8_t  cap_off = 0;
    uint32_t steps = 0;
    int found_common, found_notify, found_isr;

    vio_memset(dev, 0, sizeof(*dev));
    dev->notify_width = 2;
    pci_cfg_snapshot(bus, pci_dev, func, cfg);

    /* Walk the capability list. The first usable block of a type is the one
     * the device prefers (VirtIO 1.2 section 4.1.4.1). */
    while ((cap_off = pci_cap_next(cfg, cap_off, &steps)) != 0) {
        uint8_t  type, bar;
        uint32_t offset, length, need;
        volatile uint8_t **block;

        if (cfg[cap_off] == PCI_CAP_ID_MSIX && cap_off <= PCI_CFG_BYTES - 12u && !dev->msix_size) {
            dev->msix_cap = cap_off;
            dev->msix_size = (uint16_t)((cfg_le32(cfg, cap_off) >> 16 & 0x07FFu) + 1u);   /* N-1 */
            dev->msix_table = cfg_le32(cfg, cap_off + 4u);
        }
        if (cfg[cap_off] != PCI_CAP_ID_VENDOR || cap_off > PCI_CFG_BYTES - 16u ||
            cfg[cap_off + 2] < 16u)
            continue;
        type   = cfg[cap_off + 3];
        bar    = cfg[cap_off + 4];
        offset = cfg_le32(cfg, cap_off + 8u);
        length = cfg_le32(cfg, cap_off + 12u);

        switch (type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            block = &dev->common_cfg;
            need = VIRTIO_COMMON_Q_NOTIFY_DATA;    /* every field version 1.0 has */
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            if (cap_off > PCI_CFG_BYTES - 20u || cfg[cap_off + 2] < 20u)
                continue;                           /* no multiplier */
            {
                const struct virtio_bar *b;

                length = cfg_le32(cfg, cap_off + 12u);
                b = dev->notify_len || length < 2u ? (const struct virtio_bar *)0
                                                   : bar_probe(dev, bus, pci_dev, func, bar);
                if (b && bar_holds(b->size, offset, length)) {
                    dev->notify_phys = b->base + offset;
                    dev->notify_len = length;
                    dev->notify_off_multiplier = cfg_le32(cfg, cap_off + 16u);
                }
            }
            continue;
        case VIRTIO_PCI_CAP_ISR_CFG:
            block = &dev->isr_cfg;
            need = 1;
            break;
        case VIRTIO_PCI_CAP_DEVICE_CFG:
            block = &dev->device_cfg;
            need = VIRTIO_DEVICE_CFG_MIN;
            break;
        default:
            continue;
        }
        if (*block)
            continue;
        if (length < need) {
            klog(LOG_WARN, "virtio", "Capability type %u is too short (%u bytes)",
                 (uint64_t)type, (uint64_t)length);
            continue;
        }
        if (length > VIRTIO_REGION_MAX)
            length = VIRTIO_REGION_MAX;
        *block = bar_map(dev, bus, pci_dev, func, bar, offset, length);
        if (!*block)
            continue;
        klog(LOG_DEBUG, "virtio", "  Type %u: BAR%u+0x%x (len %u)",
             (uint64_t)type, (uint64_t)bar, (uint64_t)offset, (uint64_t)length);
        if (type == VIRTIO_PCI_CAP_COMMON_CFG) {
            dev->common_len = length;
        } else if (type == VIRTIO_PCI_CAP_DEVICE_CFG) {
            dev->device_len = length;
        }
    }
    found_common = dev->common_cfg != NULL;
    found_notify = dev->notify_len != 0;
    found_isr    = dev->isr_cfg != NULL;

    if (!found_common || !found_notify || !found_isr) {
        klog(LOG_DEBUG, "virtio", "Missing required caps: common=%u notify=%u isr=%u",
               (uint64_t)found_common, (uint64_t)found_notify,
               (uint64_t)found_isr);
        return -1;
    }

    return 0;
}

/* ---- Virtqueue ring size calculations ---- */

/* Align a value up to the given power-of-2 alignment */
static uint64_t vq_align(uint64_t val, uint64_t align)
{
    return (val + align - 1) & ~(align - 1);
}

/* Split-ring layout in one allocation (VirtIO 1.2 section 2.7): the
 * descriptor table is 16-byte aligned, the available ring 2-byte and the
 * used ring 4-byte. The available ring's length is rounded up to 4 so the
 * used ring that follows it starts on its boundary; setup and reset share
 * this so their page counts agree. */
static void vq_layout(uint16_t qsz, uint64_t *desc_sz, uint64_t *avail_sz, uint64_t *used_sz)
{
    *desc_sz  = vq_align((uint64_t)qsz * 16, 16);
    *avail_sz = vq_align(6 + (uint64_t)qsz * 2, 4);
    *used_sz  = vq_align(6 + (uint64_t)qsz * 8, 4);
}

void virtq_free(struct virtqueue *vq)
{
    uint64_t desc_sz, avail_sz, used_sz;

    if (!vq->desc)
        return;
    vq_layout(vq->size, &desc_sz, &avail_sz, &used_sz);
    pmm_free_run(vq->desc, (desc_sz + avail_sz + used_sz + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
    vq->desc  = (struct virtq_desc *)0;
    vq->avail = (struct virtq_avail *)0;
    vq->used  = (struct virtq_used *)0;
    vq->notify = (volatile uint8_t *)0;
}

int virtq_init(struct virtqueue *vq, struct virtio_pci_dev *dev,
               uint16_t queue_idx)
{
    volatile uint8_t *cfg = dev->common_cfg;
    uint16_t qsz;
    uint64_t desc_sz, avail_sz, used_sz, total;
    uint8_t *desc_mem, *avail_mem, *used_mem;
    int i;

    vq->dev       = dev;
    vq->queue_idx = queue_idx;

    /* 1. Select the queue */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_SELECT),
                  queue_idx);

    /* 2. Read queue size (number of descriptors, power of 2) */
    qsz = mmio_read16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_SIZE));
    if (qsz == 0) {
        klog(LOG_DEBUG, "virtio", "Queue %u has size 0", (uint64_t)queue_idx);
        return -1;
    }

    vq->size     = qsz;
    vq->num_free = qsz;

    /* 3. Allocate physically contiguous memory for each ring.
     *    Modern transport allows separate addresses for desc/avail/used.
     *    The rings are read through the direct map; the device gets their frames. */
    vq_layout(qsz, &desc_sz, &avail_sz, &used_sz);
    total    = desc_sz + avail_sz + used_sz;

    /* Use PMM -- virtqueue buffers can be large with multi-queue,
     * and the kernel heap is only 2 MiB (rules.md Known Gotchas). */
    uint64_t pages_needed = (total + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    desc_mem = (uint8_t *)pmm_alloc_run(pages_needed);
    if (!desc_mem) {
        klog(LOG_DEBUG, "virtio", "Cannot allocate %u bytes (%u pages) for queue %u",
               (uint64_t)total, (uint64_t)pages_needed, (uint64_t)queue_idx);
        return -1;
    }
    vio_memset(desc_mem, 0, total);

    avail_mem = desc_mem + desc_sz;
    used_mem  = avail_mem + avail_sz;

    /* 4. Set up pointers */
    vq->desc  = (struct virtq_desc *)desc_mem;
    vq->avail = (struct virtq_avail *)avail_mem;
    vq->used  = (struct virtq_used *)used_mem;

    /* 5. Initialize free descriptor chain */
    for (i = 0; i < qsz - 1; i++) {
        vq->desc[i].next  = (uint16_t)(i + 1);
        vq->desc[i].flags = VIRTQ_DESC_F_NEXT;
    }
    vq->desc[qsz - 1].next  = 0;
    vq->desc[qsz - 1].flags = 0;
    vq->free_head = 0;
    vq->last_used = 0;

    /* 6. Tell the device the queue addresses (modern: 64-bit MMIO) */
    mmio_write64(cfg, VIRTIO_COMMON_Q_DESC,  mm_hhdm_to_phys(desc_mem));
    mmio_write64(cfg, VIRTIO_COMMON_Q_AVAIL, mm_hhdm_to_phys(avail_mem));
    mmio_write64(cfg, VIRTIO_COMMON_Q_USED,  mm_hhdm_to_phys(used_mem));

    /* 7. Read the notification offset for this queue */
    vq->notify_off = mmio_read16(
        (volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_NOTIFY_OFF));

    vq->notify = virtio_notify_reg(dev, vq->notify_off, dev->notify_width);
    if (!vq->notify) {
        klog(LOG_WARN, "virtio", "Queue %u: its notify register is outside the notify block",
             (uint64_t)queue_idx);
        virtq_free(vq);
        return -1;
    }

    /* 8. Enable the queue */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_ENABLE), 1);

    klog(LOG_DEBUG, "virtio", "Queue %u: size=%u, desc=0x%x, notify_off=%u",
           (uint64_t)queue_idx, (uint64_t)qsz,
           (uint64_t)(uint64_t)desc_mem, (uint64_t)vq->notify_off);

    return 0;
}

int virtq_add_buf(struct virtqueue *vq, void *buf, uint32_t len,
                  uint16_t flags)
{
    uint16_t idx;
    /* The direction the descriptor will say: a buffer the device writes
     * must be writable to the CPU too. */
    uint64_t bus = mm_virt_to_dma_span_dir(buf, len ? len : 1u, (flags & VIRTQ_DESC_F_WRITE) != 0);

    if (vq->num_free == 0)
        return -1;
    if (bus == MM_DMA_INVALID) {
        klog(LOG_ERROR, "virtio", "virtq_add_buf: %p has no bus address", buf);
        return -1;
    }

    /* Grab a free descriptor */
    idx = vq->free_head;
    vq->free_head = vq->desc[idx].next;
    vq->num_free--;

    /* Fill in the descriptor */
    vq->desc[idx].addr  = bus;
    vq->desc[idx].len   = len;
    vq->desc[idx].flags = flags;
    vq->desc[idx].next  = 0;

    /* Add to the available ring */
    uint16_t avail_idx = vq->avail->idx % vq->size;
    vq->avail->ring[avail_idx] = idx;

    /* Memory barrier -- ensure descriptor is written before idx update */
    __asm__ volatile("mfence" ::: "memory");

    vq->avail->idx++;

    return (int)idx;
}

void virtq_kick(struct virtqueue *vq)
{
    /* Memory barrier before notify -- ensure avail->idx is visible */
    __asm__ volatile("mfence" ::: "memory");

    volatile uint8_t *notify_addr = vq->notify;

    if (!notify_addr)
        return;    /* virtq_init() refused the queue */

    if (vq->event_idx) {
        /* EVENT_IDX path (VirtIO §2.7.7.2):
         * Notify only if avail->idx crosses the avail_event threshold.
         * Uses wrapping 16-bit arithmetic:
         *   notify if (new_idx - event - 1) < (new_idx - old_idx)
         * Since we increment avail->idx by 1 per submission,
         * (new_idx - old_idx) == 1, so notify if new_idx == event + 1 */
        uint16_t new_idx = vq->avail->idx;
        uint16_t event   = virtq_avail_event(vq);

        __asm__ volatile("mfence" ::: "memory");

        /* Wrapping subtract: notify if we just crossed the threshold */
        if ((uint16_t)(new_idx - event - 1) < 1) {
            if (vq->notify_data) {
                /* NOTIFICATION_DATA (VirtIO 1.2 spec): pack queue index + avail idx
                 * Split VQ format: low 16 = vqn, high 16 = next_avail_idx */
                uint32_t data = ((uint32_t)vq->queue_idx & 0xFFFF) |
                                ((uint32_t)vq->avail->idx << 16);
                mmio_write32((volatile uint32_t *)notify_addr, data);
            } else {
                mmio_write16((volatile uint16_t *)notify_addr, vq->queue_idx);
            }
        }
    } else {
        /* Legacy path: always notify (no suppression) */
        if (vq->notify_data) {
            uint32_t data = ((uint32_t)vq->queue_idx & 0xFFFF) |
                            ((uint32_t)vq->avail->idx << 16);
            mmio_write32((volatile uint32_t *)notify_addr, data);
        } else {
            mmio_write16((volatile uint16_t *)notify_addr, vq->queue_idx);
        }
    }
}

int virtq_get_buf(struct virtqueue *vq, uint32_t *len)
{
    uint16_t used_idx;
    uint32_t desc_idx;

    /* Memory barrier -- read used->idx after device writes */
    __asm__ volatile("mfence" ::: "memory");

    if (vq->last_used == vq->used->idx)
        return -1;  /* Nothing new */

    used_idx = vq->last_used % vq->size;
    desc_idx = vq->used->ring[used_idx].id;

    /* The descriptor id is DEVICE-SUPPLIED data: a malformed or hostile
     * device can return an id outside the descriptor table, and callers
     * index their buffer arrays with it. Treat out-of-range as ring
     * corruption: consume the entry and report nothing-new so the drain
     * loop terminates instead of corrupting memory. */
    if (desc_idx >= vq->size) {
        klog(LOG_ERROR, "virtio",
             "used-ring id %u >= queue size %u -- corrupt ring entry dropped",
             (uint64_t)desc_idx, (uint64_t)vq->size);
        vq->last_used++;
        return -1;
    }

    if (len)
        *len = vq->used->ring[used_idx].len;

    vq->last_used++;

    return (int)desc_idx;
}

void virtq_free_desc(struct virtqueue *vq, uint16_t idx)
{
    vq->desc[idx].next  = vq->free_head;
    vq->desc[idx].flags = VIRTQ_DESC_F_NEXT;
    vq->free_head = idx;
    vq->num_free++;
}

uint8_t virtio_get_status(struct virtio_pci_dev *dev)
{
    return mmio_read8(dev->common_cfg + VIRTIO_COMMON_STATUS);
}

void virtio_set_status(struct virtio_pci_dev *dev, uint8_t status)
{
    mmio_write8(dev->common_cfg + VIRTIO_COMMON_STATUS, status);
}

uint8_t virtio_read_isr(struct virtio_pci_dev *dev)
{
    return mmio_read8(dev->isr_cfg);
}

uint8_t virtio_read_config_generation(struct virtio_pci_dev *dev)
{
    return mmio_read8(dev->common_cfg + VIRTIO_COMMON_CFGGEN);
}

int virtio_queue_reset(struct virtqueue *vq)
{
    volatile uint8_t *cfg;
    uint16_t qsz;
    uint64_t desc_sz, avail_sz, used_sz, total;
    uint8_t *desc_mem, *avail_mem, *used_mem;
    uint64_t pages_needed;
    uintptr_t old_desc;
    uint64_t old_pages;
    uint32_t wait;
    int i;

    if (!vq || !vq->dev || !vq->dev->common_cfg)
        return -1;

    if (vq->dev->common_len < VIRTIO_COMMON_Q_RESET + 2u)
        return -1;    /* the device has no reset register */

    cfg = vq->dev->common_cfg;
    qsz = vq->size;

    klog(LOG_DEBUG, "virtio", "Queue %u: initiating per-queue reset",
           (uint64_t)vq->queue_idx);

    /* 1. Select the queue */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_SELECT),
                  vq->queue_idx);

    /* 2. Write queue_reset = 1 to request reset */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_RESET), 1);

    /* 3. The reset is complete only when queue_reset reads back 0 (VirtIO
     * 1.2 section 4.1.4.3.2); until then the device may still use the
     * ring, so nothing is freed on a timeout. */
    wait = 100000;
    for (; wait > 0; wait--) {
        uint16_t val = mmio_read16(
            (volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_RESET));
        if (val == 0)
            break;
        __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
    }
    if (wait == 0) {
        klog(LOG_DEBUG, "virtio",
               "Queue %u: device did not complete reset",
               (uint64_t)vq->queue_idx);
        return -1;
    }

    /* 4. Free old ring memory (desc/avail/used are contiguous from one alloc) */
    old_desc = mm_hhdm_to_phys(vq->desc);
    vq_layout(qsz, &desc_sz, &avail_sz, &used_sz);
    total    = desc_sz + avail_sz + used_sz;
    old_pages = (total + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;

    for (i = 0; i < (int)old_pages; i++)
        pmm_free_frame(old_desc + (uint64_t)i * PMM_FRAME_SIZE);

    /* 5. Reallocate fresh ring memory */
    pages_needed = old_pages;
    desc_mem = (uint8_t *)pmm_alloc_run(pages_needed);
    if (!desc_mem) {
        klog(LOG_DEBUG, "virtio",
               "Queue %u: cannot reallocate ring memory",
               (uint64_t)vq->queue_idx);
        return -1;
    }
    vio_memset(desc_mem, 0, total);

    avail_mem = desc_mem + desc_sz;
    used_mem  = avail_mem + avail_sz;

    /* 6. Update virtqueue pointers */
    vq->desc  = (struct virtq_desc *)desc_mem;
    vq->avail = (struct virtq_avail *)avail_mem;
    vq->used  = (struct virtq_used *)used_mem;

    /* 7. Re-initialize free descriptor chain */
    for (i = 0; i < qsz - 1; i++) {
        vq->desc[i].next  = (uint16_t)(i + 1);
        vq->desc[i].flags = VIRTQ_DESC_F_NEXT;
    }
    vq->desc[qsz - 1].next  = 0;
    vq->desc[qsz - 1].flags = 0;
    vq->free_head = 0;
    vq->num_free  = qsz;
    vq->last_used = 0;

    /* 8. Write new ring addresses to device */
    mmio_write64(cfg, VIRTIO_COMMON_Q_DESC,  mm_hhdm_to_phys(desc_mem));
    mmio_write64(cfg, VIRTIO_COMMON_Q_AVAIL, mm_hhdm_to_phys(avail_mem));
    mmio_write64(cfg, VIRTIO_COMMON_Q_USED,  mm_hhdm_to_phys(used_mem));

    /* 9. Re-enable the reconfigured queue through queue_enable (a reset
     * queue reads back queue_enable 0 until the driver enables it). */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_ENABLE), 1);

    klog(LOG_DEBUG, "virtio",
           "Queue %u: reset complete, desc=0x%x",
           (uint64_t)vq->queue_idx, (uint64_t)(uintptr_t)desc_mem);

    return 0;
}

/* ---- MSI-X setup ---- */

/* The function's MSI-X capability and its first `entries` table entries,
 * mapped. Returns 0, or -1 with the reason logged. */
static int msix_find(struct virtio_pci_dev *dev, uint8_t bus, uint8_t pci_dev, uint8_t func,
                     uint16_t entries, uint8_t *cap_off, uint16_t *table_size,
                     volatile struct msix_table_entry **table)
{
    if (dev->msix_size == 0) {
        klog(LOG_DEBUG, "virtio", "MSI-X: capability not found");
        return -1;
    }
    *cap_off = dev->msix_cap;
    *table_size = dev->msix_size;
    if (*table_size < entries) {
        klog(LOG_DEBUG, "virtio", "MSI-X: table too small (%u entries, need %u)",
             (uint64_t)*table_size, (uint64_t)entries);
        return -1;
    }
    *table = (volatile struct msix_table_entry *)
        bar_map(dev, bus, pci_dev, func, (uint8_t)(dev->msix_table & 7u), dev->msix_table & ~7u,
                (uint32_t)entries * (uint32_t)sizeof(struct msix_table_entry));
    return *table ? 0 : -1;
}

int virtio_pci_setup_msix(struct virtio_pci_dev *dev,
                          uint8_t bus, uint8_t pci_dev, uint8_t func,
                          uint8_t *queue_vector, uint8_t *config_vector)
{
    uint8_t  msix_cap_off;
    uint16_t msix_ctrl, table_size;
    volatile struct msix_table_entry *msix_table;
    uint8_t  vec_queue, vec_config;
    uint16_t readback;

    if (msix_find(dev, bus, pci_dev, func, 2, &msix_cap_off, &table_size, &msix_table) != 0)
        return -1;

    /* Allocate IDT vectors from dynamic range */
    vec_queue = irq_alloc_vector();
    if (!vec_queue) {
        klog(LOG_DEBUG, "virtio", "MSI-X: no free IDT vector for queue");
        return -1;
    }

    vec_config = irq_alloc_vector();
    if (!vec_config) {
        irq_free_vector(vec_queue);
        klog(LOG_DEBUG, "virtio", "MSI-X: no free IDT vector for config");
        return -1;
    }

    /* Program MSI-X table entry 0: request queue interrupt */
    msix_table[0].msg_addr_lo = 0xFEE00000;  /* LAPIC base, CPU 0 */
    msix_table[0].msg_addr_hi = 0;
    msix_table[0].msg_data    = vec_queue;    /* IDT vector */
    msix_table[0].vector_ctrl = 0;            /* Unmasked */

    /* Program MSI-X table entry 1: config change interrupt */
    msix_table[1].msg_addr_lo = 0xFEE00000;
    msix_table[1].msg_addr_hi = 0;
    msix_table[1].msg_data    = vec_config;
    msix_table[1].vector_ctrl = 0;

    /* Assign MSI-X vectors in VirtIO common config:
     * queue_msix_vector for queue 0, config_msix_vector for config changes */
    volatile uint8_t *cfg = dev->common_cfg;

    /* Select queue 0 and assign MSI-X vector 0 */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_SELECT), 0);
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_MSIX_VECTOR), 0);

    /* Readback: device returns 0xFFFF if vector assignment failed */
    readback = mmio_read16(
        (volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_MSIX_VECTOR));
    if (readback == 0xFFFF) {
        klog(LOG_DEBUG, "virtio", "MSI-X: queue vector assignment rejected");
        irq_free_vector(vec_queue);
        irq_free_vector(vec_config);
        return -1;
    }

    /* Assign config change vector (MSI-X table entry 1) */
    mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_MSIX_CONFIG), 1);

    readback = mmio_read16(
        (volatile uint16_t *)(cfg + VIRTIO_COMMON_MSIX_CONFIG));
    if (readback == 0xFFFF) {
        klog(LOG_DEBUG, "virtio", "MSI-X: config vector assignment rejected");
        irq_free_vector(vec_queue);
        irq_free_vector(vec_config);
        return -1;
    }

    /* Enable MSI-X: set bit 15 in Message Control, clear function mask (bit 14) */
    msix_ctrl = pci_read16(bus, pci_dev, func, msix_cap_off + 2);
    msix_ctrl |= (1 << 15);    /* MSI-X Enable */
    msix_ctrl &= ~(1 << 14);   /* Clear Function Mask */
    pci_write16(bus, pci_dev, func, msix_cap_off + 2, msix_ctrl);

    /* Disable legacy INTx: set bit 10 in PCI Command Register */
    {
        uint16_t cmd = pci_read16(bus, pci_dev, func, PCI_COMMAND);
        cmd |= PCI_CMD_INT_DISABLE;
        pci_write16(bus, pci_dev, func, PCI_COMMAND, cmd);
    }

    *queue_vector  = vec_queue;
    *config_vector = vec_config;

    klog(LOG_DEBUG, "virtio",
           "MSI-X enabled: %u entries, queue->vec 0x%x, config->vec 0x%x",
           (uint64_t)table_size, (uint64_t)vec_queue, (uint64_t)vec_config);

    return 0;
}

int virtio_pci_setup_msix_multi(struct virtio_pci_dev *dev,
                                uint8_t bus, uint8_t pci_dev, uint8_t func,
                                uint16_t nqueues,
                                uint8_t *queue_vectors, uint8_t *config_vector)
{
    uint8_t  msix_cap_off;
    uint16_t msix_ctrl, table_size;
    volatile struct msix_table_entry *msix_table;
    uint8_t  vec_config;
    uint16_t readback;
    int i;
    int allocated = 0;

    if (nqueues >= 0x7FFu ||
        msix_find(dev, bus, pci_dev, func, (uint16_t)(nqueues + 1u), &msix_cap_off, &table_size,
                  &msix_table) != 0)
        return -1;

    /* Allocate IDT vectors: one per queue + one for config */
    for (i = 0; i < (int)nqueues; i++) {
        queue_vectors[i] = irq_alloc_vector();
        if (!queue_vectors[i]) {
            klog(LOG_DEBUG, "virtio",
                   "MSI-X multi: no free IDT vector for queue %u",
                   (uint64_t)i);
            goto fail_free;
        }
        allocated++;
    }

    vec_config = irq_alloc_vector();
    if (!vec_config) {
        klog(LOG_DEBUG, "virtio",
               "MSI-X multi: no free IDT vector for config");
        goto fail_free;
    }

    /* Program MSI-X table entries for queues */
    for (i = 0; i < (int)nqueues; i++) {
        msix_table[i].msg_addr_lo = 0xFEE00000;  /* LAPIC base, CPU 0 */
        msix_table[i].msg_addr_hi = 0;
        msix_table[i].msg_data    = queue_vectors[i];
        msix_table[i].vector_ctrl = 0;  /* Unmasked */
    }

    /* Program MSI-X table entry for config (entry N) */
    msix_table[nqueues].msg_addr_lo = 0xFEE00000;
    msix_table[nqueues].msg_addr_hi = 0;
    msix_table[nqueues].msg_data    = vec_config;
    msix_table[nqueues].vector_ctrl = 0;

    /* Assign MSI-X vectors in VirtIO common config */
    {
        volatile uint8_t *cfg = dev->common_cfg;

        for (i = 0; i < (int)nqueues; i++) {
            mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_SELECT),
                          (uint16_t)i);
            mmio_write16(
                (volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_MSIX_VECTOR),
                (uint16_t)i);

            readback = mmio_read16(
                (volatile uint16_t *)(cfg + VIRTIO_COMMON_Q_MSIX_VECTOR));
            if (readback == 0xFFFF) {
                klog(LOG_DEBUG, "virtio",
                       "MSI-X multi: queue %u vector assignment rejected",
                       (uint64_t)i);
                irq_free_vector(vec_config);
                goto fail_free;
            }
        }

        /* Assign config change vector (MSI-X table entry N) */
        mmio_write16((volatile uint16_t *)(cfg + VIRTIO_COMMON_MSIX_CONFIG),
                      nqueues);

        readback = mmio_read16(
            (volatile uint16_t *)(cfg + VIRTIO_COMMON_MSIX_CONFIG));
        if (readback == 0xFFFF) {
            klog(LOG_DEBUG, "virtio",
                   "MSI-X multi: config vector assignment rejected");
            irq_free_vector(vec_config);
            goto fail_free;
        }
    }

    /* Enable MSI-X */
    msix_ctrl = pci_read16(bus, pci_dev, func, msix_cap_off + 2);
    msix_ctrl |= (1 << 15);
    msix_ctrl &= ~(1 << 14);
    pci_write16(bus, pci_dev, func, msix_cap_off + 2, msix_ctrl);

    /* Disable legacy INTx */
    {
        uint16_t cmd = pci_read16(bus, pci_dev, func, PCI_COMMAND);
        cmd |= PCI_CMD_INT_DISABLE;
        pci_write16(bus, pci_dev, func, PCI_COMMAND, cmd);
    }

    *config_vector = vec_config;

    klog(LOG_DEBUG, "virtio",
           "MSI-X multi: %u queue vectors + config, table_size=%u",
           (uint64_t)nqueues, (uint64_t)table_size);

    return 0;

fail_free:
    for (i = 0; i < allocated; i++)
        irq_free_vector(queue_vectors[i]);
    return -1;
}
