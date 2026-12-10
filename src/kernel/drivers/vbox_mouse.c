/* ============================================================================
 * vbox_mouse.c -- VirtualBox VMMDev absolute mouse driver
 *
 * Discovers the VirtualBox Guest PCI device (0x80EE:0xCAFE), initializes
 * VMMDev protocol v1.03, and enables absolute mouse coordinates.
 *
 * Protocol overview (from OSDev wiki):
 *   1. Find PCI device (vendor 0x80EE, device 0xCAFE)
 *   2. BAR0 = I/O port base,  BAR1 = MMIO region (vmmdevmem)
 *   3. Send GuestInfo packet to announce ourselves (protocol v1.03)
 *   4. Send SetMouse packet with GUEST_CAN_ABSOLUTE flag
 *   5. Poll GetMouse packet each frame for absolute X, Y (0–0xFFFF)
 *   6. Scale to framebuffer resolution
 *
 * Buttons are NOT provided by VMMDev -- read from PS/2 mouse state internally.
 *
 * Reference: https://wiki.osdev.org/VirtualBox_Guest_Additions
 * ============================================================================ */

#include "kernel/drivers/vbox_mouse.h"
#include "kernel/drivers/mouse.h"
#include "kernel/drivers/pci.h"
#include "kernel/drivers/ioapic.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/cpuid_platform.h"
#include "kernel/idt.h"
#include "kernel/irq.h"
#include "kernel/drivers/pic.h"
#include "kernel/klog.h"
#include "kernel/boot_probe.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"

/* ---- VMMDev constants ---- */

#define VBOX_VENDOR_ID              0x80EE
#define VBOX_DEVICE_ID              0xCAFE

#define VBOX_VMMDEV_VERSION         0x00010003  /* Protocol v1.03 (legacy) */
#define VBOX_REQUEST_HEADER_VERSION 0x10001

/* Request types */
#define VBOX_REQUEST_GET_MOUSE      1
#define VBOX_REQUEST_SET_MOUSE      2
#define VBOX_REQUEST_ACK_EVENTS     41
#define VBOX_REQUEST_GUEST_INFO     50

/* Mouse feature flags */
#define VBOX_MOUSE_GUEST_CAN_ABSOLUTE   (1u << 0)
#define VBOX_MOUSE_HOST_WANTS_ABSOLUTE  (1u << 1)
#define VBOX_MOUSE_GUEST_NEEDS_HOST_CUR (1u << 2)
#define VBOX_MOUSE_NEW_PROTOCOL         (1u << 4)

/* Absolute coordinate range */
#define VBOX_ABS_MAX  0xFFFF

/* ---- VMMDev packet structures ---- */

struct vbox_header {
    uint32_t size;          /* Total packet size including header */
    uint32_t version;       /* Always VBOX_REQUEST_HEADER_VERSION */
    uint32_t request_type;  /* Request code */
    int32_t  rc;            /* Return code (filled by device) */
    uint32_t reserved1;
    uint32_t reserved2;
};

struct vbox_guest_info {
    struct vbox_header header;
    uint32_t version;       /* Protocol version */
    uint32_t ostype;        /* OS type (0 = unknown) */
};

struct vbox_mouse_absolute {
    struct vbox_header header;
    uint32_t features;      /* Capability flags */
    int32_t  x;             /* Absolute X (0–0xFFFF) */
    int32_t  y;             /* Absolute Y (0–0xFFFF) */
};

struct vbox_ack_events {
    struct vbox_header header;
    uint32_t events;        /* Events to acknowledge */
};

/* ---- Port I/O ---- */

static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline __attribute__((unused)) uint8_t inb_vbox(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* ---- Driver state ---- */

static uint8_t  active;            /* 1 if VBox mouse is operational */
static uint16_t io_port;           /* BAR0: I/O port base */
static volatile uint32_t *vmmdev_mem;  /* BAR1: MMIO region */
static uint8_t  irq_line;         /* PCI IRQ line */

/* Packets -- physically contiguous, page-aligned, used at their direct-map address */
static struct vbox_mouse_absolute *mouse_pkt;
static uintptr_t mouse_pkt_phys;

static struct vbox_ack_events *ack_pkt;
static uintptr_t ack_pkt_phys;

/* Cached absolute position (updated by poll or IRQ) */
static volatile int32_t abs_x;
static volatile int32_t abs_y;

/* ---- Helpers ---- */

static void fill_header(struct vbox_header *h, uint32_t size, uint32_t type)
{
    h->size         = size;
    h->version      = VBOX_REQUEST_HEADER_VERSION;
    h->request_type = type;
    h->rc           = 0;
    h->reserved1    = 0;
    h->reserved2    = 0;
}

/* Send a packet to VMMDev by writing its physical address to the I/O port */
static void vbox_send(uintptr_t phys_addr)
{
    outl(io_port, (uint32_t)phys_addr);
}

/* Scale 0–0xFFFF to screen pixels */
static int32_t scale_abs(int32_t val, int32_t screen_max)
{
    if (val < 0) val = 0;
    if (val > VBOX_ABS_MAX) val = VBOX_ABS_MAX;
    return (int32_t)(((uint64_t)(uint32_t)val * (uint64_t)(screen_max - 1))
                     / (uint64_t)VBOX_ABS_MAX);
}

/* Poll for latest mouse position from VMMDev.
 * Called ONLY from the IRQ handler -- the device only fills in
 * coordinates when there is a pending mouse event. */
static void vbox_mouse_poll(void)
{
    /* Prepare a GetMouse request */
    fill_header(&mouse_pkt->header,
                sizeof(struct vbox_mouse_absolute),
                VBOX_REQUEST_GET_MOUSE);
    mouse_pkt->features = 0;
    mouse_pkt->x = 0;
    mouse_pkt->y = 0;

    vbox_send(mouse_pkt_phys);

    /* Update position if request succeeded.
     * VMMDev returns absolute coords scaled 0–0xFFFF. */
    if (mouse_pkt->header.rc >= 0) {
        abs_x = scale_abs(mouse_pkt->x,
                          (int32_t)fb_get_width());
        abs_y = scale_abs(mouse_pkt->y,
                          (int32_t)fb_get_height());
    }
}

/* ---- IRQ handler ---- */

/* Claim-status body: VMMDev pending-events word says whether THIS device
 * raised the interrupt (the PCI INTx line may be shared, e.g. with the
 * ACPI SCI on VirtualBox IRQ9) */
static int vbox_irq_body(void)
{
    if (!(vmmdev_mem && vmmdev_mem[2]))
        return 0;

    /* Acknowledge all pending events */
    fill_header(&ack_pkt->header,
                sizeof(struct vbox_ack_events),
                VBOX_REQUEST_ACK_EVENTS);
    ack_pkt->events = vmmdev_mem[2];
    vbox_send(ack_pkt_phys);

    /* Poll mouse position */
    vbox_mouse_poll();
    return 1;
}

/* Shared-chain registrant (IOAPIC GSI path; EOI owned by the dispatcher) */
static int vbox_irq_shared(uint8_t vector, void *ctx)
{
    (void)vector; (void)ctx;
    return vbox_irq_body() ? IRQ_HANDLED : IRQ_NONE;
}

/* Legacy exclusive callback (PIC-only path) */
static void vbox_irq_callback(uint8_t vector, void *ctx)
{
    (void)vector;
    (void)ctx;
    (void)vbox_irq_body();
    /* EOI handled by irq_register dispatch */
}

/* ============================================================================
 * Initialization
 * ============================================================================ */

int vbox_mouse_init(void)
{
    struct pci_device pci;
    uintptr_t pkt_page;

    active = 0;
    abs_x = 0;
    abs_y = 0;

    /* Try PCI probe first: the VBoxGuest device (0x80EE:0xCAFE) is the
     * definitive signal. CPUID hypervisor bit depends on VBox's
     * "Paravirtualization Interface" setting, which users can change
     * or which VBox may set to "None" under NEM. PCI is always present
     * when VBox Guest Additions hardware is enabled. */
    pci = pci_find_device(VBOX_VENDOR_ID, VBOX_DEVICE_ID);
    if (!pci.found) {
        klog(LOG_DEBUG, "vbox", "VBoxGuest PCI device not found");
        return BOOT_PROBE_ABSENT;
    }

    /* BAR0 = I/O port base (mask low 2 bits for I/O space) */
    io_port = (uint16_t)(pci.bar[0] & 0xFFFFFFFC);

    /* BAR1 = MMIO region (mask low 4 bits for memory space). Its first page
     * holds every register used here. */
    vmmdev_mem = (volatile uint32_t *)vmm_map_mmio_uc(pci.bar[1] & 0xFFFFFFF0, 4096);
    if (!vmmdev_mem) {
        klog(LOG_ERROR, "vbox", "VMMDev registers could not be mapped");
        return BOOT_PROBE_FAILED;
    }

    irq_line = pci.irq_line;

    klog(LOG_INFO, "vbox", "VBoxGuest found: I/O 0x%x, MMIO 0x%x, IRQ %u",
         (uint64_t)io_port, (uint64_t)(pci.bar[1] & 0xFFFFFFF0),
         (uint64_t)irq_line);

    /* Enable PCI I/O space + memory space + bus mastering */
    pci_enable_bus_mastering(&pci);
    {
        uint16_t cmd = pci_read16(pci.bus, pci.dev, pci.func, PCI_COMMAND);
        cmd |= PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE;
        pci_write16(pci.bus, pci.dev, pci.func, PCI_COMMAND, cmd);
    }

    /* Allocate a page for VMMDev packets.
     * We fit all packets in one 4096-byte page. */
    pkt_page = pmm_alloc_contiguous(1);
    if (!pkt_page) {
        klog(LOG_ERROR, "vbox", "Failed to allocate packet page");
        return BOOT_PROBE_FAILED;
    }

    /* Zero the page */
    {
        uint8_t *p = (uint8_t *)mm_phys_to_hhdm(pkt_page);
        uint32_t i;
        for (i = 0; i < 4096; i++)
            p[i] = 0;
    }

    /* Layout packets within the page */
    mouse_pkt      = (struct vbox_mouse_absolute *)mm_phys_to_hhdm(pkt_page);
    mouse_pkt_phys = pkt_page;

    ack_pkt      = (struct vbox_ack_events *)mm_phys_to_hhdm(pkt_page + 256);
    ack_pkt_phys = pkt_page + 256;

    /* Send GuestInfo to announce ourselves (protocol v1.03) */
    {
        struct vbox_guest_info *info =
            (struct vbox_guest_info *)mm_phys_to_hhdm(pkt_page + 512);
        uintptr_t info_phys = pkt_page + 512;

        fill_header(&info->header,
                    sizeof(struct vbox_guest_info),
                    VBOX_REQUEST_GUEST_INFO);
        info->version = VBOX_VMMDEV_VERSION;
        info->ostype  = 0;  /* Unknown OS */

        vbox_send(info_phys);

        if (info->header.rc < 0) {
            klog(LOG_ERROR, "vbox", "GuestInfo rejected (rc=%d)",
                 (uint64_t)(uint32_t)info->header.rc);
            return BOOT_PROBE_FAILED;
        }
    }

    /* Enable absolute mouse: send SetMouse with capability flags */
    {
        fill_header(&mouse_pkt->header,
                    sizeof(struct vbox_mouse_absolute),
                    VBOX_REQUEST_SET_MOUSE);
        mouse_pkt->features = VBOX_MOUSE_GUEST_CAN_ABSOLUTE
                            | VBOX_MOUSE_NEW_PROTOCOL
                            | VBOX_MOUSE_GUEST_NEEDS_HOST_CUR;
        mouse_pkt->x = 0;
        mouse_pkt->y = 0;

        vbox_send(mouse_pkt_phys);

        if (mouse_pkt->header.rc < 0) {
            klog(LOG_ERROR, "vbox", "SetMouse failed (rc=%d)",
                 (uint64_t)(uint32_t)mouse_pkt->header.rc);
            return BOOT_PROBE_FAILED;
        }
    }

    /* Initialize position at screen center */
    abs_x = (int32_t)(fb_get_width() / 2);
    abs_y = (int32_t)(fb_get_height() / 2);

    /* Register IRQ handler via GSI-based routing. PCI INTx is
     * level-low (0x0F) and shareable -- VirtualBox routes VMMDev on
     * IRQ9, the same line as the ACPI SCI. PCI interrupt-line can be
     * unset (0) or 0xFF on APIC-routed firmware: routing those would
     * claim a bogus GSI (0 is the PIT route), so guard first like the
     * other INTx migrations. */
    if (irq_line != 0 && irq_line != 0xFF && ioapic_available()) {
        if (!irq_request_gsi_ex((uint32_t)irq_line, vbox_irq_shared,
                                (void *)0, "vbox_mouse", 0x0F, 1))
            klog(LOG_WARN, "vbox",
                 "VMMDev INTx GSI %u not routable -- IRQ disabled",
                 (uint64_t)irq_line);
    } else if (irq_line != 0 && irq_line < 16) {
        irq_register(isa_irq_to_vector(irq_line), vbox_irq_callback,
                     (void *)0, "vbox_mouse");
        /* The GSI path unmasks at the IOAPIC; the PIC path must unmask the
         * line explicitly (pic_init masks all but cascade), else VMMDev
         * interrupts stay masked and the IRQ path is dead. */
        pic_unmask_irq(irq_line);
    } else {
        klog(LOG_WARN, "vbox",
             "VMMDev PCI IRQ line %u invalid -- IRQ disabled",
             (uint64_t)irq_line);
    }

    /* Enable all VMMDev interrupts via the MMIO region.
     * Offset [3] (uint32_t index 3 = byte offset 12) is the IRQ mask. */
    if (vmmdev_mem)
        vmmdev_mem[3] = 0xFFFFFFFF;

    active = 1;
    klog(LOG_INFO, "vbox", "VBox absolute mouse enabled (IRQ %u)",
         (uint64_t)irq_line);

    return 0;
}

/* ============================================================================
 * State query
 * ============================================================================ */

struct mouse_state vbox_mouse_get_state(void)
{
    struct mouse_state s;

    /* Poll VMMDev for current absolute position.
     * Also done in the IRQ handler, but polling here as a fallback
     * ensures the cursor moves even if VBox IRQs aren't delivering. */
    vbox_mouse_poll();

    s.x = abs_x;
    s.y = abs_y;
    /* VMMDev does NOT provide buttons -- read from PS/2 mouse internally
     * so the compositor doesn't need to merge two drivers. */
    {
        struct mouse_state ps = mouse_get_state();
        s.buttons = ps.buttons;
    }
    return s;
}

uint8_t vbox_mouse_available(void)
{
    return active;
}
