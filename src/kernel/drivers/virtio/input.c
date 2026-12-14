/* ============================================================================
 * virtio_input.c -- VirtIO Input device driver (tablet / absolute mouse)
 *
 * Discovers a virtio-input PCI device (vendor 0x1AF4, device 0x1052),
 * initialises the event virtqueue via the modern PCI transport, and
 * processes Linux evdev-style events delivered via VirtIO.
 *
 * Absolute X/Y values are scaled from the device range (0-32767) to
 * framebuffer resolution.
 *
 * The device has two virtqueues:
 *   VQ 0 -- eventq:  device → driver (input events)
 *   VQ 1 -- statusq: driver → device (LED status, unused here)
 *
 * We pre-fill eventq with receive buffers. The device writes events into
 * them and returns them via the used ring. We process the events and
 * recycle the buffers.
 * ============================================================================ */

#include "kernel/drivers/virtio/input.h"
#include "kernel/drivers/virtio/virtio.h"
#include "kernel/drivers/pci.h"
#include "kernel/idt.h"
#include "kernel/irq.h"
#include "kernel/drivers/pic.h"
#include "kernel/drivers/ioapic.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"
#include "kernel/boot_probe.h"
#include "kernel/mm/heap.h"
#include "kernel/drivers/mouse.h"
#include "kernel/drivers/framebuffer.h"

/* ---- VirtIO tablet axis range (QEMU default) ---- */
#define VIRTIO_ABS_MAX  32767

/* ---- Event receive buffer pool ---- */
#define EVENT_BUF_COUNT  64

/* ---- Driver state ---- */
static struct virtio_pci_dev pci_dev;   /* PCI MMIO bases */
static uint8_t  irq_line;              /* PCI IRQ line */
static uint8_t  active;                /* 1 if driver is operational */

static struct virtqueue eventq;         /* VQ 0: device → driver events */

/* Pre-allocated event buffers.  Each holds one virtio_input_event. */
static struct virtio_input_event event_bufs[EVENT_BUF_COUNT]
    __attribute__((aligned(8)));

/* Events consumed and buffers handed back to the device: diagnostics, and
 * the proof that a device write reached the buffer the driver named. */
static volatile uint64_t s_events_seen;
static volatile uint64_t s_events_requeued;

/* Current absolute mouse state (updated by IRQ handler or poll) */
static volatile int32_t abs_x;
static volatile int32_t abs_y;
static volatile uint8_t btn_state;     /* MOUSE_BTN_LEFT etc. */

/* Pending absolute values before SYN_REPORT */
static volatile int32_t pending_x;
static volatile int32_t pending_y;
static volatile uint8_t pending_btn;
static volatile uint8_t has_pending;

/* ---- Helpers ---- */

/* Scale a 0-32767 absolute value to screen pixels */
static int32_t scale_abs(int32_t val, int32_t screen_max)
{
    if (val < 0) val = 0;
    if (val > VIRTIO_ABS_MAX) val = VIRTIO_ABS_MAX;

    return (int32_t)(((uint64_t)val * (uint64_t)(screen_max - 1))
                     / (uint64_t)VIRTIO_ABS_MAX);
}

/* Process one evdev event */
static void process_event(const struct virtio_input_event *ev)
{
    switch (ev->type) {
    case EV_ABS:
        if (ev->code == ABS_X) {
            pending_x = scale_abs((int32_t)ev->value,
                                  (int32_t)fb_get_width());
            has_pending = 1;
        } else if (ev->code == ABS_Y) {
            pending_y = scale_abs((int32_t)ev->value,
                                  (int32_t)fb_get_height());
            has_pending = 1;
        }
        break;

    case EV_KEY:
        if (ev->code == BTN_LEFT) {
            if (ev->value)
                pending_btn |= MOUSE_BTN_LEFT;
            else
                pending_btn &= (uint8_t)~MOUSE_BTN_LEFT;
            has_pending = 1;
        } else if (ev->code == BTN_RIGHT) {
            if (ev->value)
                pending_btn |= MOUSE_BTN_RIGHT;
            else
                pending_btn &= (uint8_t)~MOUSE_BTN_RIGHT;
            has_pending = 1;
        } else if (ev->code == BTN_MIDDLE) {
            if (ev->value)
                pending_btn |= MOUSE_BTN_MIDDLE;
            else
                pending_btn &= (uint8_t)~MOUSE_BTN_MIDDLE;
            has_pending = 1;
        }
        break;

    case EV_SYN:
        if (ev->code == SYN_REPORT && has_pending) {
            /* Commit pending state atomically and forward immediately to the
             * merged mouse producer at report time (strict lock order:
             * s_eventq_lock -> mouse_lock) so fast press+release pairs and
             * held-move excursions never collapse before compositor poll. */
            abs_x     = pending_x;
            abs_y     = pending_y;
            btn_state = pending_btn;
            has_pending = 0;
            mouse_merge_absolute(abs_x, abs_y, btn_state);
        }
        break;

    default:
        break;
    }
}

/* The event queue and the pointer state it feeds are shared by the IRQ
 * handler and virtio_input_get_state()'s poll, which can run on another CPU
 * at the same time: two drains would pop the same used entry, process it
 * twice and requeue one descriptor twice. One irqsave lock serializes them;
 * the poll also reads the state under it so x, y and buttons agree. */
static DEFINE_SPINLOCK(s_eventq_lock);

/* Drain all completed events from the used ring. Called with s_eventq_lock
 * held; what it would log is returned in *first and *lost so the caller logs
 * after dropping the lock. */
/* Set in *first_type once the first event's buffer is back on the ring. */
#define DRAIN_FIRST_REQUEUED 0x10000u

static void drain_eventq_locked(int *first, uint32_t *first_type, int *lost, int *recycled)
{
    uint32_t len;
    int idx;

    while ((idx = virtq_get_buf(&eventq, &len)) >= 0) {
        /* virtq_get_buf bounds idx to the queue size, but event_bufs is
         * only EVENT_BUF_COUNT entries -- never index past it, not even
         * on the recycle path */
        if (idx >= EVENT_BUF_COUNT)
            continue;
        if (len >= sizeof(struct virtio_input_event)) {
            process_event(&event_bufs[idx]);
            uint64_t seen = __atomic_fetch_add(&s_events_seen, 1, __ATOMIC_RELAXED);
            if (seen == 0) {
                *first = idx;
                *first_type = event_bufs[idx].type;
            } else if (seen == EVENT_BUF_COUNT) {
                /* More completions than buffers: this one came back through
                 * a buffer the driver had handed back, so a recycled
                 * descriptor reaches the same image buffer. Said once. */
                *recycled = idx;
            }
        }

        /* Recycle the buffer: re-add to available ring */
        virtq_free_desc(&eventq, (uint16_t)idx);
        if (virtq_add_buf(&eventq, &event_bufs[idx],
                          sizeof(struct virtio_input_event),
                          VIRTQ_DESC_F_WRITE) >= 0) {
            __atomic_fetch_add(&s_events_requeued, 1, __ATOMIC_RELAXED);
            if (*first == idx)
                *first_type |= DRAIN_FIRST_REQUEUED;
        } else {
            (*lost)++;
        }
    }

    /* Notify device that we refilled buffers */
    virtq_kick(&eventq);
}

static void drain_report(int first, uint32_t first_type, int lost, int recycled)
{
    if (recycled >= 0)
        klog(LOG_INFO, "virtio-input", "a handed-back event buffer completed again (buffer %d)",
             (uint64_t)recycled);
    if (first >= 0)
        klog(LOG_INFO, "virtio-input", "first event received (buffer %d, type %u), buffer %s",
             (uint64_t)first, (uint64_t)(first_type & 0xFFFFu),
             (first_type & DRAIN_FIRST_REQUEUED) ? "handed back" : "NOT handed back");
    if (lost != 0)
        klog(LOG_WARN, "virtio-input", "%d event buffers could not be requeued", (uint64_t)lost);
}

static void drain_eventq(void)
{
    uint64_t flags;
    int first = -1, lost = 0, recycled = -1;
    uint32_t first_type = 0;

    spin_lock_irqsave(&s_eventq_lock, &flags);
    drain_eventq_locked(&first, &first_type, &lost, &recycled);
    spin_unlock_irqrestore(&s_eventq_lock, flags);
    drain_report(first, first_type, lost, recycled);
}

/* ---- IRQ handler ---- */
/* Claim-status body: the virtio ISR status read (which also acks) says
 * whether THIS device raised the interrupt (INTx line may be shared) */
static int virtio_input_irq_body(void)
{
    if (!virtio_read_isr(&pci_dev))
        return 0;

    /* Process events */
    drain_eventq();
    return 1;
}

/* Shared-chain registrant (IOAPIC GSI path; EOI owned by the dispatcher) */
static int virtio_input_irq_shared(uint8_t vector, void *ctx)
{
    (void)vector; (void)ctx;
    return virtio_input_irq_body() ? IRQ_HANDLED : IRQ_NONE;
}

/* IDT-level handler (PIC-only fallback path) */
static uint64_t virtio_input_irq(struct interrupt_frame *frame)
{
    (void)virtio_input_irq_body();
    irq_eoi(irq_line);
    return (uint64_t)frame;
}

/* ---- Public API ---- */

int virtio_input_init(void)
{
    struct pci_device pci;
    int i;

    active = 0;
    abs_x = (int32_t)fb_get_width() / 2;
    abs_y = (int32_t)fb_get_height() / 2;
    btn_state = 0;
    pending_x = abs_x;
    pending_y = abs_y;
    pending_btn = 0;
    has_pending = 0;

    /* Find the VirtIO input device on PCI bus (modern ID) */
    pci = pci_find_device(VIRTIO_PCI_VENDOR, VIRTIO_PCI_DEV_INPUT);
    if (!pci.found) {
        klog(LOG_DEBUG, "virtio", "No virtio-input device found");
        return BOOT_PROBE_ABSENT;
    }

    irq_line = pci.irq_line;

    klog(LOG_DEBUG, "virtio", "Found at PCI %u:%u.%u, IRQ %u",
           (uint64_t)pci.bus, (uint64_t)pci.dev, (uint64_t)pci.func,
           (uint64_t)irq_line);

    /* Enable PCI bus mastering + memory space */
    pci_enable_bus_mastering(&pci);

    /* ---- Discover VirtIO MMIO regions via PCI capabilities ---- */
    if (virtio_pci_init(&pci_dev, pci.bus, pci.dev, pci.func) < 0) {
        klog(LOG_DEBUG, "virtio", "Failed to parse PCI capabilities");
        return BOOT_PROBE_FAILED;
    }

    /* ---- VirtIO initialization sequence (spec §3.1) ---- */

    /* 1. Reset device */
    virtio_set_status(&pci_dev, 0);

    /* 2. Acknowledge the device */
    virtio_set_status(&pci_dev, VIRTIO_STATUS_ACKNOWLEDGE);

    /* 3. Set DRIVER bit */
    virtio_set_status(&pci_dev,
                      VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    /* 4. Skip feature negotiation for now (accept no features).
     *    Select feature page 0, write 0 to driver features. */
    {
        volatile uint8_t *cfg = pci_dev.common_cfg;
        volatile uint32_t *gfsel = (volatile uint32_t *)(cfg +
                                    VIRTIO_COMMON_GFSELECT);
        volatile uint32_t *gf = (volatile uint32_t *)(cfg +
                                  VIRTIO_COMMON_GF);
        *gfsel = 0;
        *gf    = 0;
        *gfsel = 1;
        *gf    = 0;
    }

    /* 5. Set FEATURES_OK */
    virtio_set_status(&pci_dev,
                      VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                      VIRTIO_STATUS_FEATURES_OK);

    /* Verify FEATURES_OK is still set */
    if (!(virtio_get_status(&pci_dev) & VIRTIO_STATUS_FEATURES_OK)) {
        klog(LOG_DEBUG, "virtio", "Device did not accept features");
        virtio_set_status(&pci_dev, VIRTIO_STATUS_FAILED);
        return BOOT_PROBE_FAILED;
    }

    /* 6. Set up eventq (VQ 0) */
    if (virtq_init(&eventq, &pci_dev, 0) < 0) {
        klog(LOG_DEBUG, "virtio", "Failed to init eventq");
        virtio_set_status(&pci_dev, VIRTIO_STATUS_FAILED);
        return BOOT_PROBE_FAILED;
    }

    /* 7. Pre-fill eventq with receive buffers */
    for (i = 0; i < EVENT_BUF_COUNT && i < eventq.size; i++) {
        virtq_add_buf(&eventq, &event_bufs[i],
                      sizeof(struct virtio_input_event),
                      VIRTQ_DESC_F_WRITE);
    }
    virtq_kick(&eventq);

    /* 8. Register IRQ handler. PCI INTx is level-low (0x0F) and the
     * line may be shared -- go through the shared GSI API on IOAPIC
     * systems (the old bare IDT install received nothing there). PCI
     * interrupt-line can be unset/0xFF on APIC-routed firmware;
     * isa_irq_to_vector() returns 0 (the divide-error vector) for
     * those -- never register on it. */
    if (irq_line != 0 && irq_line != 0xFF && ioapic_available()) {
        if (!irq_request_gsi_ex((uint32_t)irq_line, virtio_input_irq_shared,
                                (void *)0, "virtio-input", 0x0F, 1))
            klog(LOG_WARN, "input",
                 "virtio-input: INTx GSI %u not routable -- IRQ disabled",
                 (uint64_t)irq_line);
    } else if (irq_line != 0 && irq_line < 16) {
        /* irq_line 0 is unset, not ISA IRQ0 -- registering there would
         * steal the PIT vector (0x20) */
        idt_register_handler(isa_irq_to_vector(irq_line), virtio_input_irq);
        pic_unmask_irq(irq_line);
    } else {
        klog(LOG_WARN, "input",
             "virtio-input: PCI IRQ line %u not a valid ISA line -- IRQ disabled",
             (uint64_t)irq_line);
    }

    /* 9. Set DRIVER_OK -- device is live */
    virtio_set_status(&pci_dev,
                      VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                      VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);

    active = 1;
    klog(LOG_DEBUG, "virtio", "VirtIO input initialized (tablet mode, IRQ %u)",
           (uint64_t)irq_line);

    return 0;
}

struct virtio_input_state virtio_input_get_state(void)
{
    struct virtio_input_state s;
    uint64_t flags;
    int first = -1, lost = 0, recycled = -1;
    uint32_t first_type = 0;

    /* Poll for any pending events (in case IRQ was missed), and read the
     * state in the same hold so an IRQ-side drain cannot tear it. */
    spin_lock_irqsave(&s_eventq_lock, &flags);
    if (active)
        drain_eventq_locked(&first, &first_type, &lost, &recycled);
    s.x       = abs_x;
    s.y       = abs_y;
    s.buttons = btn_state;
    spin_unlock_irqrestore(&s_eventq_lock, flags);
    drain_report(first, first_type, lost, recycled);
    return s;
}

uint8_t virtio_input_available(void)
{
    return active;
}

uint64_t virtio_input_events_seen(void)
{
    return __atomic_load_n(&s_events_seen, __ATOMIC_RELAXED);
}

uint64_t virtio_input_events_requeued(void)
{
    return __atomic_load_n(&s_events_requeued, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
void virtio_input_test_inject_event(uint16_t type, uint16_t code, uint32_t value)
{
    struct virtio_input_event ev;
    uint64_t flags;
    ev.type = type;
    ev.code = code;
    ev.value = value;
    spin_lock_irqsave(&s_eventq_lock, &flags);
    process_event(&ev);
    spin_unlock_irqrestore(&s_eventq_lock, flags);
}
#endif
