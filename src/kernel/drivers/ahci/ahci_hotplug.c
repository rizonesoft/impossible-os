/* ============================================================================
 * ahci_hotplug.c -- AHCI Hot-Plug Detection and Management
 *
 * Handles PxIS.PCS (Port Connect Change) and PxIS.PRCS (PhyRdy Change)
 * interrupts for native SATA hot-plug support.
 *
 * On insertion: clear SERR, wait BSY, read SIG, identify, probe partitions.
 * On removal: stop engine, flush, unmount, release resources.
 *
 * CAP.SXS (bit 5) = External SATA support
 * CAP.SMPS (bit 28) = Mechanical presence switch
 * ============================================================================ */

#include "kernel/drivers/ahci_internal.h"
#include "registry.h"

/* Hot-plug statistics */
static uint32_t hotplug_insertions;
static uint32_t hotplug_removals;
static uint32_t hotplug_errors;

/* ---- What the registry says of a port ----
 *
 * The events are seen in the interrupt, and a change to the registry calls whoever
 * watches the key, which is work for a thread: the interrupt sets the port's bit, and
 * the worker thread writes the port, as it is by then (ahci_start_registry_jobs()). The bit
 * stays until that has worked. */
static uint32_t hotplug_pending;

void ahci_hotplug_publish(int port_idx)
{
    __atomic_fetch_or(&hotplug_pending, 1U << port_idx, __ATOMIC_RELEASE);
}

static long hotplug_write_port(const struct ahci_port *port)
{
    char model[sizeof(port->model)], serial[sizeof(port->serial)];
    char path[] = "HARDWARE\\AHCI\\Port00\\HotPlug";
    char *at = path + sizeof("HARDWARE\\AHCI\\Port") - 1;
    const char *rest = "\\HotPlug";
    uint64_t flags, bytes;
    int active, atapi;
    HKEY key;
    long rc;

    if (port->port_num >= 10)
        *at++ = (char)('0' + port->port_num / 10);
    *at++ = (char)('0' + port->port_num % 10);
    do
        *at++ = *rest;
    while (*rest++);

    /* The interrupt that changes the port runs on this CPU: no event falls in between. */
    flags = local_irq_save();
    active = port->active;
    atapi = port->is_atapi;
    bytes = port->sectors * port->sector_size;
    __builtin_memcpy(model, port->model, sizeof(model));
    __builtin_memcpy(serial, port->serial, sizeof(serial));
    local_irq_restore(flags);

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, (char *)0, 0, KEY_ALL_ACCESS, (void *)0, &key, (uint32_t *)0);
    if (rc != 0)
        return rc;
    if (active) {
        rc = RegSetString(key, "Model", model);
        if (rc == 0)
            rc = RegSetString(key, "Serial", serial);
        if (rc == 0)
            rc = RegSetDword(key, "SizeMB", (uint32_t)(bytes >> 20));
        if (rc == 0)
            rc = RegSetString(key, "Type", atapi ? "ATAPI" : "SATA");
    }
    if (rc == 0)
        rc = RegSetString(key, "Event", active ? "Inserted" : "Removed");
    RegCloseKey(key);
    return rc;
}

void ahci_hotplug_write_pending(void)
{
    uint32_t todo;

    if (!__atomic_load_n(&hotplug_pending, __ATOMIC_RELAXED))
        return;
    todo = __atomic_exchange_n(&hotplug_pending, 0, __ATOMIC_ACQUIRE);
    for (; todo; todo &= todo - 1) {
        int i = __builtin_ctz(todo);

        if (hotplug_write_port(&ports[i]) != 0)
            ahci_hotplug_publish(i);
    }
}

/* ---- Hot-plug insertion handler ---- */

/* Called from ISR context when PxSSTS.DET transitions to 3 (device present).
 * Schedules deferred initialization since we can't do heavy work in ISR. */
void ahci_hotplug_insert(int port_idx)
{
    struct ahci_port *p = &ports[port_idx];
    volatile uint8_t *pregs = p->regs;
    uint32_t ssts, sig, tfd;
    uint32_t wait;

    klog(LOG_INFO, "ahci",
           "Port %u: hot-plug insertion detected",
           (uint64_t)p->port_num);

    /* Step 1: Clear SERR to dismiss stale link-up errors */
    port_write(pregs, AHCI_PxSERR, 0xFFFFFFFF);

    /* Step 2: Wait for BSY to clear (device ready after spin-up) */
    wait = 3000000;  /* ~3 seconds for slow drives */
    while (wait--) {
        tfd = port_read(pregs, AHCI_PxTFD);
        if (!(tfd & AHCI_PxTFD_BSY))
            break;
        __asm__ volatile ("inb $0x80, %%al" ::: "al", "memory");
    }

    if (wait == 0) {
        klog(LOG_WARN, "ahci",
               "Port %u: hot-plug device BSY stuck after insertion",
               (uint64_t)p->port_num);
        hotplug_errors++;
        return;
    }

    /* Step 3: Verify device is still present */
    ssts = port_read(pregs, AHCI_PxSSTS);
    if ((ssts & AHCI_SSTS_DET_MASK) != AHCI_SSTS_DET_OK) {
        klog(LOG_DEBUG, "ahci",
               "Port %u: device disappeared before identification",
               (uint64_t)p->port_num);
        hotplug_errors++;
        return;
    }

    /* Step 4: Read device signature */
    sig = port_read(pregs, AHCI_PxSIG);
    p->sig = sig;

    switch (sig) {
    case AHCI_SIG_ATA:
        p->device_type = AHCI_DEV_ATA;
        p->is_atapi = 0;
        p->sector_size = 512;
        break;

    case AHCI_SIG_ATAPI:
        p->device_type = AHCI_DEV_ATAPI;
        p->is_atapi = 1;
        p->sector_size = 2048;
        klog(LOG_INFO, "ahci",
             "Port %u: hot-plug ATAPI device",
             (uint64_t)p->port_num);
        break;

    default:
        klog(LOG_DEBUG, "ahci",
             "Port %u: hot-plug unknown signature 0x%x",
             (uint64_t)p->port_num, (uint64_t)sig);
        hotplug_errors++;
        return;
    }

    /* Step 5: Ensure command engine is running */
    if (!(port_read(pregs, AHCI_PxCMD) & AHCI_PxCMD_ST)) {
        port_start_cmd(pregs);
    }

    /* Step 6: Run IDENTIFY to get model, serial, capacity */
    if (p->is_atapi) {
        if (atapi_do_identify(p) != 0) {
            klog(LOG_WARN, "ahci",
                   "Port %u: hot-plug ATAPI IDENTIFY failed",
                   (uint64_t)p->port_num);
            hotplug_errors++;
            return;
        }
        atapi_read_capacity(p);
    } else {
        if (ahci_do_identify(p) != 0) {
            klog(LOG_WARN, "ahci",
                   "Port %u: hot-plug IDENTIFY failed",
                   (uint64_t)p->port_num);
            hotplug_errors++;
            return;
        }
    }

    p->active = 1;

    {
        uint64_t size_mb = (p->sectors * p->sector_size) >> 20;
        klog(LOG_INFO, "ahci",
               "Port %u: hot-plug \"%s\" detected (%u MiB, %s)",
               (uint64_t)p->port_num,
               p->model,
               size_mb,
               p->is_atapi ? "ATAPI" : "SATA");
    }

    hotplug_insertions++;

    /* Step 7: Expose to Registry */
    ahci_hotplug_publish(port_idx);

    /* Step 8: Attempt partition probe (if GPT/MBR probing is available)
     * This would call into the block device layer to enumerate partitions.
     * For now, log that the device is ready for partition probing. */
    klog(LOG_INFO, "ahci",
           "Port %u: device ready for partition probing",
           (uint64_t)p->port_num);
}

/* ---- Hot-plug removal handler ---- */

/* Called when PxSSTS.DET transitions to 0 (no device). */
void ahci_hotplug_remove(int port_idx)
{
    struct ahci_port *p = &ports[port_idx];
    volatile uint8_t *pregs = p->regs;

    klog(LOG_INFO, "ahci",
           "Port %u: hot-plug removal detected (\"%s\")",
           (uint64_t)p->port_num,
           p->active ? p->model : "<unknown>");

    if (!p->active) {
        klog(LOG_DEBUG, "ahci",
               "Port %u: removal on inactive port -- ignoring",
               (uint64_t)p->port_num);
        return;
    }

    /* Step 1: Close NCQ and claim every pending tag as failed, under the
     * completion lock and BEFORE any hardware transition: stopping the engine
     * and clearing PxIS empties the registers a concurrent poller reads, so a
     * request left unclaimed would complete as a success. The failures are
     * NOT published yet: a waiter that saw one could free its buffer while the
     * engine still runs DMA into it. They are published, and the callbacks
     * run, only after the engine is stopped (Step 3b). A poller meanwhile sees
     * its tag already claimed and keeps waiting. */
    uint32_t gone_tags = 0;
    struct ahci_tag_done gone[32];
    {
        uint64_t flags;
        int t;

        if (!ahci_tag_lock(p, &flags)) {
            klog(LOG_ERROR, "ahci",
                 "Port %u: removal re-entered under its own completion lock; not removed",
                 (uint64_t)p->port_num);
            return;
        }
        p->ncq_closed = 1;
        gone_tags = ahci_tags_claim(p, 0xFFFFFFFFu) | p->tags_held;
        p->tags_held = 0;
        for (t = 0; t < 32; t++)
            if (gone_tags & (1U << t))
                p->tag_status[t] = -1;
        ahci_tags_detach(p, gone_tags, 1, gone);
        ahci_tag_unlock(p, flags);
    }

    /* Step 1b: Stop command engine */
    int stopped = port_stop_cmd(pregs);

    /* Step 2: Flush dirty buffers -- skip if device is already gone.
     * Check PxSSTS.DET first; if 0, the device is physically absent. */
    {
        uint32_t ssts = port_read(pregs, AHCI_PxSSTS);
        if ((ssts & AHCI_SSTS_DET_MASK) == AHCI_SSTS_DET_OK) {
            /* Device still partially present -- try to flush */
            klog(LOG_DEBUG, "ahci",
                   "Port %u: attempting cache flush before removal",
                   (uint64_t)p->port_num);
            /* Best-effort flush: don't block on failure */
            port_start_cmd(pregs);
            ahci_flush(port_idx);
            stopped = port_stop_cmd(pregs);
        }
    }

    /* Step 3: Clear all pending interrupts and errors */
    port_write(pregs, AHCI_PxIS, 0xFFFFFFFF);
    port_write(pregs, AHCI_PxSERR, 0xFFFFFFFF);

    /* Step 3b: only a CONFIRMED stop (PxCMD.CR and FR clear) puts the
     * buffers out of the HBA's reach, so only then may a waiter or a callback
     * see its request fail. An engine that will not stop keeps them: its
     * waiters stay blocked rather than free memory the HBA can still write. */
    if (stopped) {
        ahci_tags_complete(p, gone_tags);
        ahci_tags_run(port_idx, gone);
    } else if (gone_tags) {
        klog(LOG_ERROR, "ahci",
             "Port %u: command engine did not stop on removal; "
             "%u NCQ request(s) held so their buffers stay out of DMA reach",
             (uint64_t)p->port_num, (uint64_t)__builtin_popcount(gone_tags));
    }

    /* Step 4: Mark port as inactive */
    p->active = 0;
    p->device_type = AHCI_DEV_NULL;
    p->sectors = 0;

    /* Step 6: Signal completion event for any waiters */
    event_set(&p->completion);

    hotplug_removals++;

    /* Step 7: Update Registry */
    ahci_hotplug_publish(port_idx);

    klog(LOG_INFO, "ahci",
           "Port %u: removal complete -- resources released",
           (uint64_t)p->port_num);
}

/* ---- ISR hot-plug event dispatcher ---- */

/* Called from ahci_irq_handler when PxIS.PCS or PxIS.PRCS is set.
 * Examines PxSSTS.DET to determine insertion vs removal. */
void ahci_hotplug_check(int port_idx)
{
    struct ahci_port *p = &ports[port_idx];
    volatile uint8_t *pregs = p->regs;
    uint32_t ssts;

    /* Clear SERR diagnostic bits (PCS/PRCS cause DIAG.X/DIAG.N) */
    port_write(pregs, AHCI_PxSERR,
               AHCI_PxSERR_DIAG_X | AHCI_PxSERR_DIAG_N);

    ssts = port_read(pregs, AHCI_PxSSTS);

    if ((ssts & AHCI_SSTS_DET_MASK) == AHCI_SSTS_DET_OK) {
        /* DET = 3: device present and communication established */
        if (!p->active) {
            ahci_hotplug_insert(port_idx);
        }
    } else {
        /* DET = 0 or other: device removed or link down */
        if (p->active) {
            ahci_hotplug_remove(port_idx);
        }
    }
}

/* ---- Hot-plug statistics ---- */

void ahci_hotplug_flush_stats(void)
{
    HKEY hk;
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE,
                       "HARDWARE\\AHCI\\HotPlug",
                       0, NULL, 0, 0, NULL, &hk, NULL) == 0) {
        RegSetDword(hk, "Insertions", hotplug_insertions);
        RegSetDword(hk, "Removals",   hotplug_removals);
        RegSetDword(hk, "Errors",     hotplug_errors);
        RegCloseKey(hk);
    }
}
