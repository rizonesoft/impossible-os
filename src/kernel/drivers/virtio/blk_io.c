/* blk_io.c -- Block read/write I/O (3-descriptor chain) */

#include "kernel/drivers/virtio/blk_internal.h"
#include "kernel/bugcheck.h"
#include "kernel/timer.h"

/* ---- Device submission gate ----
 * One request in flight per device, owned by one thread from descriptor
 * allocation to completion or quiesce. It is device-wide, not per queue,
 * because a timed-out request is quiesced by resetting the device (or its
 * queue) while the owner still holds the gate and its stack frame: no other
 * request can then be mid-flight on a ring the reset rebuilds. The gate is
 * re-entrant for its owner, since the reset re-runs initialisation, which
 * issues its own GET_ID request. A CAS word, as for the NVMe I/O queue: a
 * spinlock would hold IRQs off across the completion wait. Multi-queue
 * concurrency is 05-storage TODO-01's (Q92). */
static void *gate_owner;      /* owning thread, or GATE_EARLY before the scheduler */
static uint32_t gate_depth;   /* nesting held by gate_owner */
#define GATE_EARLY ((void *)1)

static void *gate_self(void)
{
    void *t = (void *)thread_current();

    return t ? t : GATE_EARLY;
}

int virtio_blk_queue_enter(uint16_t *qi)
{
    uint16_t q = get_queue_idx();
    void *self = gate_self();
    uint64_t start = uptime_ns();

    if (q >= VIRTIO_BLK_MAX_QUEUES)
        return -1;
    if (__atomic_load_n(&gate_owner, __ATOMIC_ACQUIRE) == self) {
        gate_depth++;
        *qi = q;
        return 0;
    }
    for (;;) {
        void *expect = (void *)0;

        if (__atomic_compare_exchange_n(&gate_owner, &expect, self, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
        if (uptime_ns() - start >= VIRTIO_BLK_GATE_WAIT_MS * 1000000ULL) {
            klog(LOG_ERROR, "virtio", "Device busy for %u ms, request refused",
                 (uint64_t)VIRTIO_BLK_GATE_WAIT_MS);
            return -1;
        }
        sleep_ms(1);
    }
    gate_depth = 1;
    *qi = q;
    return 0;
}

void virtio_blk_queue_exit(uint16_t qi)
{
    (void)qi;
    if (--gate_depth == 0)
        __atomic_store_n(&gate_owner, (void *)0, __ATOMIC_RELEASE);
}

/* Wait, after a kick, until queue qi's used index moves past last_used.
 * An event is only a wakeup: one left signalled by an earlier request whose
 * completion was seen by polling must not end this wait, so the ring is
 * checked after every wake. Returns 1 on completion, 0 on timeout. */
int virtio_blk_event_wait_used(uint16_t qi, uint32_t timeout_ms)
{
    uint64_t now = uptime_ns(), deadline = now + timeout_ms * 1000000ULL;

    for (; now < deadline; now = uptime_ns()) {
        mb();
        if (blk_vqs[qi].used->idx != blk_vqs[qi].last_used)
            return 1;
        if (!event_wait_timeout(&io_completions[qi], (uint32_t)((deadline - now + 999999u) / 1000000u)))
            break;
    }
    mb();
    return blk_vqs[qi].used->idx != blk_vqs[qi].last_used;
}

/* 1 once the request is over for the device: stop() says so, or the used index
 * has moved past `last`. 0 when neither came in VIRTIO_BLK_STOP_TRIES. */
#define VIRTIO_BLK_STOP_TRIES 10u
int virtio_blk_fence(int (*stop)(void), const volatile uint16_t *used, uint16_t last)
{
    uint32_t i;

    for (i = 0; i < VIRTIO_BLK_STOP_TRIES; i++) {
        if (stop())
            return 1;
        mb();
        if (*used != last)
            return 1;
    }
    return 0;
}

static int blk_stop(void)
{
    return virtio_pci_stop(&blk_dev, saved_pci_bus, saved_pci_dev, saved_pci_func);
}

/* Take the device offline with its DMA fenced. The device is not
 * re-initialised here: recovery never recurses through a probe that can itself
 * time out. The caller is about to give back its stack and its buffer, so a
 * device that will not stop writing to them stops the machine; or, in a probe
 * on another CPU, that CPU, for good, with both. */
static void virtio_blk_take_offline(uint16_t qi)
{
    blk_initialized = 0;
    blk_use_events = 0;
    klog(LOG_ERROR, "virtio", "Queue %u timed out: device taken offline", (uint64_t)qi);
    if (!virtio_blk_fence(blk_stop, &blk_vqs[qi].used->idx, blk_vqs[qi].last_used)) {
        klog(LOG_FATAL, "virtio", "The disk will not stop writing to memory it was lent");
        KeBugCheckEx(BUGCHECK_IOS_INVARIANT_VIOLATION, qi, saved_pci_bus, saved_pci_dev, saved_pci_func);
    }
}

/* A request on queue qi timed out: the device may still own its descriptors
 * and the owner's buffers. Called with the gate held, before the owner
 * returns. A queue reset the device completes (VirtIO 1.2 section
 * 4.1.4.3.2: queue_reset reads back 0) ends its use of that queue and the
 * device stays online; otherwise the device is fenced and taken offline.
 * Descriptors are rebuilt by the reset or abandoned with the device, never
 * freed here. */
void virtio_blk_quiesce_timeout(uint16_t qi)
{
    error_stats.timeouts++;
    merge_reset();
    if (has_ring_reset && virtio_queue_reset(&blk_vqs[qi]) == 0) {
        error_stats.resets++;
        klog(LOG_WARN, "virtio", "Queue %u timed out and was reset", (uint64_t)qi);
        return;
    }
    virtio_blk_take_offline(qi);
}

/* ---- Block I/O ---- */
static int virtio_blk_do_io_held(uint16_t qi, uint32_t type, uint64_t sector, uint32_t len, void *buffer)
{
    struct virtio_blk_req req;
    uint8_t status_byte = 0xFF;
    int d0, d1, d2;
    uint32_t timeout;
    uint64_t rflags;
    uint64_t submit_tsc = rdtsc_read();  /* Latency telemetry: stamp submission */
    int lat_type = (type == VIRTIO_BLK_T_IN) ? LAT_TYPE_READ : LAT_TYPE_WRITE;
    int dev_writes = virtio_blk_data_dev_writes(type);
    uint64_t req_bus, buf_bus = 0, st_bus;

    if (!blk_initialized)
        return -1;
    /* Enforce size_max first: a request the device cannot take is refused
     * before any page-table walk. */
    if (topo.size_max > 0 && len > topo.size_max) {
        klog(LOG_DEBUG, "virtio", "I/O size %u exceeds size_max %u",
               (uint64_t)len, (uint64_t)topo.size_max);
        return -1;
    }
    /* Every piece has one bus address for its whole length, in the direction
     * the descriptor will say; refused before a descriptor is taken. */
    if (!vblk_dma(&req, sizeof(req), 0, &req_bus) ||
        !vblk_dma(&status_byte, 1, 1, &st_bus) ||
        (len != 0u && !vblk_dma(buffer, len, dev_writes, &buf_bus)))
        return -1;

    /* Build request header */
    req.type     = type;
    req.reserved = 0;
    req.sector   = sector;

    /* Allocate descriptors and build chain */
    if (has_indirect) {
        /* Indirect path: build 3-entry indirect table on stack,
         * allocate only 1 descriptor from main ring (saves 2 slots). */
        struct virtq_desc indirect[3];
        uint64_t tbl_bus;
        int di;

        if (blk_vqs[qi].num_free < 1) {
            klog(LOG_DEBUG, "virtio", "No free descriptor for indirect I/O");
            return -1;
        }
        if (!vblk_dma(indirect, sizeof(indirect), 0, &tbl_bus))
            return -1;

        /* Build indirect table: header + data + status */
        indirect[0].addr  = req_bus;
        indirect[0].len   = sizeof(struct virtio_blk_req);
        indirect[0].flags = VIRTQ_DESC_F_NEXT;
        indirect[0].next  = 1;

        indirect[1].addr  = buf_bus;
        indirect[1].len   = len;
        indirect[1].flags = VIRTQ_DESC_F_NEXT;
        if (dev_writes)
            indirect[1].flags |= VIRTQ_DESC_F_WRITE;
        indirect[1].next  = 2;

        indirect[2].addr  = st_bus;
        indirect[2].len   = 1;
        indirect[2].flags = VIRTQ_DESC_F_WRITE;
        indirect[2].next  = 0;

        /* Allocate 1 primary descriptor */
        d0 = blk_vqs[qi].free_head;
        blk_vqs[qi].free_head = blk_vqs[qi].desc[d0].next;
        blk_vqs[qi].num_free--;

        /* Primary descriptor: points to indirect table */
        blk_vqs[qi].desc[d0].addr  = tbl_bus;
        blk_vqs[qi].desc[d0].len   = 3 * 16;  /* 3 entries × 16 bytes each */
        blk_vqs[qi].desc[d0].flags = VIRTQ_DESC_F_INDIRECT;
        blk_vqs[qi].desc[d0].next  = 0;

        d1 = -1;  /* Mark as unused for cleanup */
        d2 = -1;

        /* Add to available ring */
        di = (int)(blk_vqs[qi].avail->idx % blk_vqs[qi].size);
        blk_vqs[qi].avail->ring[di] = (uint16_t)d0;

        wmb();
        blk_vqs[qi].avail->idx++;
        mb();

        /* Wait for completion -- adaptive strategy */
        __asm__ volatile ("pushfq; popq %0" : "=r"(rflags));
        virtio_irq_flags[qi] = 0;
        __asm__ volatile ("sti");

        virtq_kick(&blk_vqs[qi]);

        {
            int current_mode = (blk_use_events && adaptive.enabled)
                               ? adaptive.mode
                               : VIRTIO_IO_MODE_INTERRUPT;

            if (!blk_use_events) {
                timeout = 5000000;
                for (; timeout > 0; timeout--) {
                    mb();
                    if (blk_vqs[qi].used->idx != blk_vqs[qi].last_used)
                        break;
                    __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
                }
                if (timeout == 0) {
                    klog(LOG_DEBUG, "virtio",
                           "I/O timeout (indirect poll, avail=%u, used=%u)",
                           (uint64_t)blk_vqs[qi].avail->idx,
                           (uint64_t)blk_vqs[qi].used->idx);
                    if (!(rflags & (1 << 9)))
                        __asm__ volatile ("cli");
                    virtio_blk_quiesce_timeout(qi);
                    return -1;
                }
            } else if (current_mode == VIRTIO_IO_MODE_POLL) {
                timeout = 5000000;
                for (; timeout > 0; timeout--) {
                    mb();
                    if (blk_vqs[qi].used->idx != blk_vqs[qi].last_used)
                        break;
                    __asm__ volatile ("pause");
                }
                if (timeout == 0) {
                    klog(LOG_DEBUG, "virtio",
                           "I/O timeout (indirect adaptive poll)");
                    if (!(rflags & (1 << 9)))
                        __asm__ volatile ("cli");
                    virtio_blk_quiesce_timeout(qi);
                    return -1;
                }
            } else if (current_mode == VIRTIO_IO_MODE_HYBRID) {
                if (!hybrid_spin_poll(&blk_vqs[qi], adaptive.spin_us)) {
                    if (!virtio_blk_event_wait_used(qi, 5000)) {
                        klog(LOG_DEBUG, "virtio",
                               "I/O timeout (indirect hybrid)");
                        if (!(rflags & (1 << 9)))
                            __asm__ volatile ("cli");
                        virtio_blk_quiesce_timeout(qi);
                        return -1;
                    }
                }
            } else {
                if (!virtio_blk_event_wait_used(qi, 5000)) {
                    klog(LOG_DEBUG, "virtio",
                           "I/O timeout (indirect, avail=%u, used=%u)",
                           (uint64_t)blk_vqs[qi].avail->idx,
                           (uint64_t)blk_vqs[qi].used->idx);
                    if (!(rflags & (1 << 9)))
                        __asm__ volatile ("cli");
                    virtio_blk_quiesce_timeout(qi);
                    return -1;
                }
            }
        }

        if (!(rflags & (1 << 9)))
            __asm__ volatile ("cli");

        rmb();
        blk_vqs[qi].last_used++;
        if (has_event_idx)
            virtq_used_event(&blk_vqs[qi]) = blk_vqs[qi].last_used;
        virtq_free_desc(&blk_vqs[qi], (uint16_t)d0);

        adaptive.io_count++;
        queue_stats[qi].io_completed++;
        queue_stats[qi].io_count_window++;
        latency_record(submit_tsc, lat_type);
        adaptive_check_window();

        return (status_byte == VIRTIO_BLK_S_OK) ? 0 : -1;
    }

    /* Direct path: allocate 3 descriptors from the virtqueue free list */
    if (blk_vqs[qi].num_free < 3) {
        klog(LOG_DEBUG, "virtio", "No free descriptors");
        return -1;
    }

    /* Descriptor 0: request header (device-readable) */
    d0 = blk_vqs[qi].free_head;
    blk_vqs[qi].free_head = blk_vqs[qi].desc[d0].next;
    blk_vqs[qi].num_free--;

    blk_vqs[qi].desc[d0].addr  = req_bus;
    blk_vqs[qi].desc[d0].len   = sizeof(struct virtio_blk_req);
    blk_vqs[qi].desc[d0].flags = VIRTQ_DESC_F_NEXT;

    /* Descriptor 1: data buffer */
    d1 = blk_vqs[qi].free_head;
    blk_vqs[qi].free_head = blk_vqs[qi].desc[d1].next;
    blk_vqs[qi].num_free--;

    blk_vqs[qi].desc[d0].next = (uint16_t)d1;

    blk_vqs[qi].desc[d1].addr  = buf_bus;
    blk_vqs[qi].desc[d1].len   = len;
    blk_vqs[qi].desc[d1].flags = VIRTQ_DESC_F_NEXT;
    if (dev_writes)
        blk_vqs[qi].desc[d1].flags |= VIRTQ_DESC_F_WRITE;  /* device writes to buf */

    /* Descriptor 2: status byte (device-writable) */
    d2 = blk_vqs[qi].free_head;
    blk_vqs[qi].free_head = blk_vqs[qi].desc[d2].next;
    blk_vqs[qi].num_free--;

    blk_vqs[qi].desc[d1].next = (uint16_t)d2;

    blk_vqs[qi].desc[d2].addr  = st_bus;
    blk_vqs[qi].desc[d2].len   = 1;
    blk_vqs[qi].desc[d2].flags = VIRTQ_DESC_F_WRITE;
    blk_vqs[qi].desc[d2].next  = 0;

    /* Add chain head to available ring */
    {
        uint16_t avail_idx = blk_vqs[qi].avail->idx % blk_vqs[qi].size;
        blk_vqs[qi].avail->ring[avail_idx] = (uint16_t)d0;
    }

    /* VirtIO §2.7.13.1: driver MUST perform a suitable device-specific
     * memory barrier before the avail->idx update to ensure the device
     * sees the descriptor chain written above. */
    wmb();
    blk_vqs[qi].avail->idx++;

    /* Barrier before notification: device must see the new avail->idx
     * before we write the notification register. */
    mb();

    /* ---- Adaptive completion strategy ---- */
    {
        int current_mode = (blk_use_events && adaptive.enabled)
                           ? adaptive.mode
                           : VIRTIO_IO_MODE_INTERRUPT;

        /* POLL mode: suppress device interrupts */
        if (current_mode == VIRTIO_IO_MODE_POLL) {
            blk_vqs[qi].avail->flags |= VIRTQ_AVAIL_F_NO_INTERRUPT;
            wmb();
        } else {
            blk_vqs[qi].avail->flags &= ~VIRTQ_AVAIL_F_NO_INTERRUPT;
            wmb();
        }

        /* Clear completion flag and enable CPU interrupts */
        __asm__ volatile ("pushfq; popq %0" : "=r"(rflags));
        virtio_irq_flags[qi] = 0;
        __asm__ volatile ("sti");

        /* Notify device (modern MMIO notification) */
        virtq_kick(&blk_vqs[qi]);

        /* Wait for completion -- mode-dependent strategy */
        if (!blk_use_events) {
            /* Pre-scheduler: always poll (no events available) */
            timeout = 5000000;
            for (; timeout > 0; timeout--) {
                mb();
                if (blk_vqs[qi].used->idx != blk_vqs[qi].last_used)
                    break;
                __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
            }
            if (timeout == 0) {
                klog(LOG_DEBUG, "virtio",
                       "I/O timeout (poll, avail=%u, used=%u)",
                       (uint64_t)blk_vqs[qi].avail->idx,
                       (uint64_t)blk_vqs[qi].used->idx);
                if (!(rflags & (1 << 9)))
                    __asm__ volatile ("cli");
                virtio_blk_quiesce_timeout(qi);
                return -1;
            }
        } else if (current_mode == VIRTIO_IO_MODE_POLL) {
            /* Pure polling: spin on used->idx with timeout */
            timeout = 5000000;
            for (; timeout > 0; timeout--) {
                mb();
                if (blk_vqs[qi].used->idx != blk_vqs[qi].last_used)
                    break;
                __asm__ volatile ("pause");
            }
            if (timeout == 0) {
                klog(LOG_DEBUG, "virtio",
                       "I/O timeout (adaptive poll, avail=%u, used=%u)",
                       (uint64_t)blk_vqs[qi].avail->idx,
                       (uint64_t)blk_vqs[qi].used->idx);
                if (!(rflags & (1 << 9)))
                    __asm__ volatile ("cli");
                virtio_blk_quiesce_timeout(qi);
                return -1;
            }
        } else if (current_mode == VIRTIO_IO_MODE_HYBRID) {
            /* Hybrid: brief rdtsc spin, then fallback to ISR */
            if (!hybrid_spin_poll(&blk_vqs[qi], adaptive.spin_us)) {
                /* Spin didn't catch it -- fall back to ISR wait */
                if (!virtio_blk_event_wait_used(qi, 5000)) {
                    klog(LOG_DEBUG, "virtio",
                           "I/O timeout (hybrid, avail=%u, used=%u)",
                           (uint64_t)blk_vqs[qi].avail->idx,
                           (uint64_t)blk_vqs[qi].used->idx);
                    if (!(rflags & (1 << 9)))
                        __asm__ volatile ("cli");
                    virtio_blk_quiesce_timeout(qi);
                    return -1;
                }
            }
        } else {
            /* Pure interrupt: ISR calls event_set(), we block here */
            if (!virtio_blk_event_wait_used(qi, 5000)) {
                klog(LOG_DEBUG, "virtio",
                       "I/O timeout (event, avail=%u, used=%u)",
                       (uint64_t)blk_vqs[qi].avail->idx,
                       (uint64_t)blk_vqs[qi].used->idx);
                if (!(rflags & (1 << 9)))
                    __asm__ volatile ("cli");
                virtio_blk_quiesce_timeout(qi);
                return -1;
            }
        }
    }

    /* Restore interrupt state */
    if (!(rflags & (1 << 9)))
        __asm__ volatile ("cli");

    /* VirtIO §2.7.14: after reading used->idx, driver MUST perform
     * a read barrier before accessing used->ring[] entries. */
    rmb();

    /* Consume the used ring entry */
    blk_vqs[qi].last_used++;
    if (has_event_idx)
        virtq_used_event(&blk_vqs[qi]) = blk_vqs[qi].last_used;

    /* Free all three descriptors */
    virtq_free_desc(&blk_vqs[qi], (uint16_t)d0);
    virtq_free_desc(&blk_vqs[qi], (uint16_t)d1);
    virtq_free_desc(&blk_vqs[qi], (uint16_t)d2);

    /* Track IOPS for adaptive mode switching */
    adaptive.io_count++;
    queue_stats[qi].io_completed++;
    queue_stats[qi].io_count_window++;
    latency_record(submit_tsc, lat_type);
    adaptive_check_window();

    /* Differentiate status codes */
    if (status_byte == VIRTIO_BLK_S_OK)
        return VIRTIO_IO_OK;
    if (status_byte == VIRTIO_BLK_S_UNSUPP) {
        error_stats.unsupp_errors++;
        return VIRTIO_IO_UNSUPP;
    }
    /* S_IOERR or any unknown status */
    error_stats.io_errors++;
    return VIRTIO_IO_IOERR;
}

/* One request in flight per queue: the descriptor free list, the avail
 * ring and last_used are owned by the gate holder (virtio_blk_queue_enter). */
int virtio_blk_do_io(uint32_t type, uint64_t sector,
                             uint32_t len, void *buffer)
{
    uint16_t qi;
    int rc;

    if (virtio_blk_queue_enter(&qi) != 0)
        return -1;
    rc = virtio_blk_do_io_held(qi, type, sector, len, buffer);
    virtio_blk_queue_exit(qi);
    return rc;
}


