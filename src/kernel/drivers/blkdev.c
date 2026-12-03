/* ============================================================================
 * blkdev.c -- Block Device Abstraction Layer
 *
 * Manages a global registry of block devices. Each hardware driver
 * (ATA, VirtIO-blk, AHCI) registers its device(s) at init time.
 * Higher layers (VFS, filesystem drivers) use blkdev_read/write()
 * without knowing which hardware driver backs the device.
 * ============================================================================ */

#include "kernel/drivers/blkdev.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"

/* ---- Device registry ----
 * Entries live in chunks of BLKDEV_CHUNK allocated as registration needs
 * them, so a pointer from blkdev_get never moves and the registry holds a
 * whole disk's partitions (GPT_MAX_RESULTS each) on every disk present.
 * Registration and unregistration take reg_lock; an entry is filled before
 * num_devices is published with a release store, so a reader that loads the
 * count with acquire sees only complete entries. */
#define BLKDEV_CHUNK 16
_Static_assert(BLKDEV_MAX % BLKDEV_CHUNK == 0, "BLKDEV_MAX is whole chunks");
static struct blkdev *chunks[BLKDEV_MAX / BLKDEV_CHUNK];
static int            num_devices;
static DEFINE_SPINLOCK(reg_lock);

static struct blkdev *blk_slot(int i)
{
    return &chunks[i / BLKDEV_CHUNK][i % BLKDEV_CHUNK];
}

static int blk_count(void)
{
    return __atomic_load_n(&num_devices, __ATOMIC_ACQUIRE);
}

/* ---- String helpers ---- */
static int blk_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void blk_strncpy(char *dst, const char *src, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* ---- API ---- */

int blkdev_register(const struct blkdev *dev)
{
    struct blkdev *fresh = (struct blkdev *)0;
    struct blkdev *d;
    uint64_t irq_flags;
    int n;

    if (!dev || !dev->name[0] || !dev->read) {
        klog(LOG_DEBUG, "blk", "Invalid device registration");
        return -1;
    }

    /* The chunk is allocated outside the lock; a racing registration that
     * installed it first leaves this one to be freed. */
    n = blk_count();
    if (n < BLKDEV_MAX && !__atomic_load_n(&chunks[n / BLKDEV_CHUNK], __ATOMIC_ACQUIRE))
        fresh = (struct blkdev *)kmalloc_zeroed(BLKDEV_CHUNK * sizeof(struct blkdev));

    spin_lock_irqsave(&reg_lock, &irq_flags);
    n = num_devices;
    if (n >= BLKDEV_MAX) {
        spin_unlock_irqrestore(&reg_lock, irq_flags);
        if (fresh)
            kfree(fresh);
        klog(LOG_ERROR, "blk", "Registry full (%u devices): %s not registered",
             (uint64_t)BLKDEV_MAX, dev->name);
        return -1;
    }
    if (!chunks[n / BLKDEV_CHUNK]) {
        if (!fresh) {
            spin_unlock_irqrestore(&reg_lock, irq_flags);
            klog(LOG_ERROR, "blk", "No memory to register %s", dev->name);
            return -1;
        }
        __atomic_store_n(&chunks[n / BLKDEV_CHUNK], fresh, __ATOMIC_RELEASE);
        fresh = (struct blkdev *)0;
    }

    d = blk_slot(n);
    blk_strncpy(d->name, dev->name, sizeof(d->name));
    d->sector_size  = dev->sector_size;
    d->sector_count = dev->sector_count;
    d->read         = dev->read;
    d->write        = dev->write;
    d->flush        = dev->flush;
    d->discard      = dev->discard;
    d->shutdown     = dev->shutdown;
    d->driver_data  = dev->driver_data;
    d->active       = 1;

    __atomic_store_n(&num_devices, n + 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&reg_lock, irq_flags);
    if (fresh)
        kfree(fresh);
    return 0;
}

int blkdev_unregister(const char *name)
{
    uint64_t irq_flags;
    int i, n;

    spin_lock_irqsave(&reg_lock, &irq_flags);
    n = num_devices;
    for (i = 0; i < n; i++) {
        struct blkdev *d = blk_slot(i);
        if (d->active && blk_strcmp(d->name, name) == 0) {
            d->active  = 0;
            d->read    = (blkdev_read_fn)0;
            d->write   = (blkdev_write_fn)0;
            d->flush   = (blkdev_flush_fn)0;
            d->discard = (blkdev_discard_fn)0;
            spin_unlock_irqrestore(&reg_lock, irq_flags);
            klog(LOG_DEBUG, "blk", "%s: unregistered", d->name);
            return 0;
        }
    }
    spin_unlock_irqrestore(&reg_lock, irq_flags);
    return -1;
}

const struct blkdev *blkdev_get(const char *name)
{
    int i, n = blk_count();
    for (i = 0; i < n; i++) {
        const struct blkdev *d = blk_slot(i);
        if (d->active && blk_strcmp(d->name, name) == 0)
            return d;
    }
    return (const struct blkdev *)0;
}

const struct blkdev *blkdev_get_by_index(int index)
{
    if (index < 0 || index >= blk_count())
        return (const struct blkdev *)0;
    if (!blk_slot(index)->active)
        return (const struct blkdev *)0;
    return blk_slot(index);
}

int blkdev_read(const struct blkdev *dev, uint64_t lba, uint32_t count,
                void *buf)
{
    if (!dev || !dev->read || !dev->active)
        return -1;
    return dev->read(lba, count, buf, dev->driver_data);
}

int blkdev_write(const struct blkdev *dev, uint64_t lba, uint32_t count,
                 const void *buf)
{
    if (!dev || !dev->write || !dev->active)
        return -1;
    return dev->write(lba, count, buf, dev->driver_data);
}

int blkdev_sync(const struct blkdev *dev)
{
    if (!dev || !dev->active)
        return -1;
    /* If no flush callback, device has no cache -- success by default */
    if (!dev->flush)
        return 0;
    return dev->flush(dev->driver_data);
}

int blkdev_discard(const struct blkdev *dev, uint64_t lba, uint32_t count)
{
    if (!dev || !dev->active)
        return -1;
    /* If no discard callback, device doesn't support TRIM -- success (no-op) */
    if (!dev->discard)
        return 0;
    return dev->discard(lba, count, dev->driver_data);
}

int blkdev_count(void)
{
    return blk_count();
}

int blkdev_update_capacity(const char *name, uint64_t new_sector_count)
{
    int i, n = blk_count();
    for (i = 0; i < n; i++) {
        if (blk_slot(i)->active && blk_strcmp(blk_slot(i)->name, name) == 0) {
            uint64_t old = blk_slot(i)->sector_count;
            blk_slot(i)->sector_count = new_sector_count;
            klog(LOG_DEBUG, "blk", "%s: capacity updated %u -> %u sectors",
                   blk_slot(i)->name, old, new_sector_count);
            return 0;
        }
    }
    return -1;
}

void blkdev_list(void)
{
    int i, n = blk_count();

    if (n == 0) {
        klog(LOG_DEBUG, "blk", "No block devices registered");
        return;
    }

    klog(LOG_DEBUG, "blk", "%u block device(s):", (uint64_t)n);
    for (i = 0; i < n; i++) {
        if (!blk_slot(i)->active)
            continue;

        uint64_t size_mb = (blk_slot(i)->sector_count *
                            (uint64_t)blk_slot(i)->sector_size) / (1024 * 1024);
        klog(LOG_DEBUG, "blk", "  %s: %u MiB (%u sectors, %u B/sec)",
               blk_slot(i)->name,
               size_mb,
               (uint64_t)blk_slot(i)->sector_count,
               (uint64_t)blk_slot(i)->sector_size);
    }
}

int blkdev_shutdown_all(void)
{
    int i, failures = 0, n = blk_count();

    /* Flush every device's write cache first so cached writes reach media
     * before any controller stops accepting commands. A failed flush is a
     * durability hazard -- count + log it so the caller does not advertise a
     * clean shutdown. */
    for (i = 0; i < n; i++) {
        if (blk_slot(i)->active && blk_slot(i)->flush) {
            if (blk_slot(i)->flush(blk_slot(i)->driver_data) != 0) {
                klog(LOG_ERROR, "blk", "%s: cache flush FAILED on shutdown",
                     blk_slot(i)->name);
                failures++;
            }
        }
    }
    /* Then issue each controller's clean-shutdown handshake. */
    for (i = 0; i < n; i++) {
        if (blk_slot(i)->active && blk_slot(i)->shutdown) {
            if (blk_slot(i)->shutdown(blk_slot(i)->driver_data) != 0) {
                klog(LOG_WARN, "blk", "%s: controller shutdown FAILED",
                     blk_slot(i)->name);
                failures++;
            }
        }
    }
    return failures;
}
